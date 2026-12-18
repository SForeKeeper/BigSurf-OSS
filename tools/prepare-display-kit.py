#!/usr/bin/env python3
"""Stage a validated display kext into a tools/surface.py kit for a display boot. Run with python3 -I.

Kit variants (--variant, required; the boot mode is tools/stage-display.py boot-args --mode). Each carries the
early bundle org.bigsurf.DisplayEarly (BigSurfDisplayEarly-NNN.kext, IOService-only with Boot KC libraries, so
OpenCore can inject it). The framebuffer bundle org.bigsurf.Display (#44, build variant `adopt`) links IOGraphicsFamily
and goes into the Auxiliary KC instead (tools/stage-auxkc.py); no OpenCore kit carries it.
  ram-early    org.bigsurf.DisplayEarly, build variant `early`, boot mode ram-early (#36 R2-B: bigsurf-ram=3 plus
               the window; the early kext moves the scanout and the console to RAM before IONDRV starts)
  probe        org.bigsurf.DisplayEarly (candidate-early/), build variant `early`, boot mode probe
               (bigsurf-display-probe=1|2; IONDRV stays the framebuffer).
  ram-early-xe org.bigsurf.DisplayEarly, build variant `early`, boot mode ram-early-xe (#102: ram-early plus
               bigsurfxe=1 bigsurf-ram-xe=1). Needs --with-xe and --tlbto keep|drop: the base is a
               tools/prepare-xe-kit.py kit (its kit/, prepared with --boot-profile ram) whose BigSurfXe Kernel.Add
               entry the kit keeps (DK-XE-CONTRACT).

Model: tools/prepare-xe-kit.py. The kit is a copy of a base kit (kit.json, config.plist, Kexts/) plus exactly one
Kernel/Add entry (the variant's bundle) at the end; nothing else in the config changes (boot-args included:
the owner applies them, tools/stage-display.py boot-args prints the diff from the live value), except, with
--resolution WxH (#46), UEFI.Output.Resolution: the GOP mode, fixed for the boot, whose frame DisplayEarly moves to
RAM; the planned boot-args then carry the matching GGTT window (stage-display.py --resolution: 0x2000000 at
2880x1920). It also writes `uninstall-kit/`, the base config under holder C (the base resolution included), which
tools/stage-display.py uninstall installs.

Checks before anything is written:
  DK-VALIDATION   the tools/test-display.py report passed (offline_verdict PASS, no FAIL) and names this binary
  DK-BUILD        build.json: candidate only, not installed, not hardware qualified, a build variant the kit
                  variant accepts (KIT_VARIANTS), binary hash
  DK-BUNDLE-*     exactly Contents/Info.plist and Contents/MacOS/<executable>; Info.plist equal to the bundle's
                  source (drivers/Display/Info.plist or drivers/Display/early/Info.plist); a thin x86_64
                  MH_KEXT_BUNDLE
  DK-BASE-INSTALLED  the base config is the one the newest private/deploys/ record installed (the host's record
                  of the ESP); refused otherwise unless --force-base. Lane D's kit or another lane's may have been
                  installed on top of the base you had in mind: prepare from that record instead
                  (--base-kit private/deploys/<newest>; its kexts are already on the ESP).
  DK-RESOLUTION   the staged UEFI.Output.Resolution is a supported GOP mode (stage-display.py RESOLUTIONS) and the
                  planned window holds its RAM block (frame + one page)
  DK-BOOTARGS     the base config's own NVRAM boot-args must not carry bigsurfxe=1 (an NVRAM reset would boot
                  a display boot with Lane D armed); the planned value never carries it.
  DK-NO-XE        an early-bundle kit carries no enabled BigSurfXe Kernel.Add entry (it refuses a loaded BigSurfXe).
                  --without-xe removes the base's BigSurfXe* entries (and Kexts/BigSurfXe*) from the kit only:
                  the base stays the installed record (DK-BASE-INSTALLED), uninstall-kit/ restores it byte for
                  byte, and the BigSurfXe bundle stays on the ESP, unused, as Lane D's livebase-*-noxe bases.
  DK-XE-CONTRACT  ram-early-xe instead of DK-NO-XE (--with-xe): the base is the kit/ of a prepare-xe-kit.py output
                  (its manifest.json, or --xe-manifest) prepared with --boot-profile ram; the base config is that
                  kit's staged config, its one enabled BigSurfXe entry is the manifest's, Kexts/<that kext> carries
                  the manifest's binary, and the build.json the manifest names (hash-checked) passed and was built
                  from sources containing XE_CONTRACT_COMMITS: every file each commit changed that the build lists
                  in input_files hashes to that file at the commit or a later commit on HEAD's history (git, read
                  only). The kit keeps the entry; DK-BASE-INSTALLED then usually needs --force-base (the xe kit is
                  not installed yet: stage-display.py install re-checks the ESP).
Never contacts the Surface, never signs or loads anything.
"""
import argparse
from datetime import datetime, timezone
import hashlib
import json
from pathlib import Path
import plistlib
import re
import runpy
import shutil
import struct
import subprocess

ROOT = Path(__file__).resolve().parents[1]
OCVALIDATE = ROOT / 'build/oc/Utilities/ocvalidate/ocvalidate'
DEPLOYS = ROOT / 'private/deploys'
# The two bundles built from drivers/Display (tools/build-display.py --bundle) and where test-display.py puts them.
BUNDLES = {
    'framebuffer': {'executable': 'BigSurfDisplay', 'identifier': 'org.bigsurf.Display',
                    'info': ROOT / 'drivers/Display/Info.plist', 'candidate': 'candidate',
                    'binary_key': 'candidate_binary_sha256', 'build_key': 'candidate_build_json_sha256'},
    'early': {'executable': 'BigSurfDisplayEarly', 'identifier': 'org.bigsurf.DisplayEarly',
              'info': ROOT / 'drivers/Display/early/Info.plist', 'candidate': 'candidate-early',
              'binary_key': 'early_candidate_binary_sha256', 'build_key': 'early_candidate_build_json_sha256'},
}
BUNDLE_IDS = {spec['identifier'] for spec in BUNDLES.values()}


def bundle_files(kind):
    return {'Contents/Info.plist', f'Contents/MacOS/{BUNDLES[kind]["executable"]}'}


NAME_RE = re.compile(r'[A-Za-z0-9][A-Za-z0-9_-]{0,79}\Z')
SERIAL_RE = re.compile(r'[0-9]{3}\Z')
RESOLUTION_RE = re.compile(r'([0-9]{3,5})x([0-9]{3,5})(?:@[0-9]+)?\Z')
KIT_JSON_KEYS = ('name', 'holder', 'risk', 'description')
BASE_ITEMS = ('kit.json', 'config.plist', 'Kexts')   # what surface.py install reads from a kit
HOLDER = 'C'
# #102: the BigSurfXe sources a ram-early-xe kit's xe build must contain (stage-2a RAM admission, PAT hold).
XE_CONTRACT_COMMITS = ('06e8152', '6f4087a')
XE_KIT_TOOL = 'tools/prepare-xe-kit.py'
# kit variant -> bundle, accepted build.json variants, stage-display.py boot mode, issue, Kernel.Add comment;
# no_xe: the kit may not carry an enabled BigSurfXe (DK-NO-XE); with_xe: it keeps the base's (DK-XE-CONTRACT).
# BUNDLES['framebuffer'] stays for the checks tools/stage-auxkc.py shares (check_inputs, check_bundle).
KIT_VARIANTS = {
    'ram-early': {'bundle': 'early', 'builds': ('early',), 'mode': 'ram-early', 'issue': 36,
                  'what': '#36 early RAM redirect (R2-B)', 'inert': 'bigsurf-ram=3 and the GGTT window',
                  'no_xe': True},
    'probe': {'bundle': 'early', 'builds': ('early',), 'mode': 'probe', 'issue': 36,
              'what': '#36 probe-only (K5, early bundle)', 'inert': 'bigsurf-display-probe=1|2', 'no_xe': True},
    'ram-early-xe': {'bundle': 'early', 'builds': ('early',), 'mode': 'ram-early-xe', 'issue': 102,
                     'what': '#102 early RAM redirect with BigSurfXe', 'inert': 'bigsurf-ram=3 and the GGTT window',
                     'no_xe': False, 'with_xe': True},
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


def stage_tool():
    """tools/stage-display.py as a library (boot_args_plan, StageError)."""
    return runpy.run_path(str(ROOT / 'tools/stage-display.py'))


# ---------------------------------------------------------------------------
# Validation report, build record and bundle

def load_validation(path):
    report = Path(path).resolve() / 'report.json'
    if not report.is_file():
        raise KitError(f'no tools/test-display.py report.json in {path}')
    return json.loads(report.read_text()), report


def load_build(path):
    path = Path(path).resolve()
    build_json = path / 'build.json' if path.is_dir() else path
    if not build_json.is_file():
        raise KitError(f'no build.json at {path}')
    return json.loads(build_json.read_text()), build_json


def check_inputs(validation, build, build_json, binary_sha, variant='ram-early', kind=None):
    """DK-VALIDATION/-BUILD/-BUILD-RECORD for a kit variant, or for `kind` ({'bundle', 'builds'}) when given
    (tools/stage-auxkc.py passes the framebuffer bundle and its `adopt` build)."""
    counts = validation.get('counts') or {}
    kind = kind or KIT_VARIANTS[variant]
    spec = BUNDLES[kind['bundle']]
    return [
        check('DK-VALIDATION', validation.get('offline_verdict') == 'PASS' and counts.get('FAIL') == 0 and
              validation.get('source_hashes') == validation.get('source_hashes_after') and
              validation.get(spec['binary_key']) == binary_sha,
              {'offline_verdict': validation.get('offline_verdict'), 'counts': counts,
               spec['binary_key']: validation.get(spec['binary_key']), 'binary_sha256': binary_sha}),
        check('DK-BUILD', build.get('candidate_only') is True and build.get('hardware_qualified') is False and
              build.get('installation_performed') is False and
              build.get('variant') in kind['builds'] and build.get('binary_sha256') == binary_sha,
              dict({k: build.get(k) for k in ('candidate_only', 'hardware_qualified', 'installation_performed',
                                              'variant', 'binary_sha256')}, kit_variant=variant,
                   accepted_build_variants=list(kind['builds']))),
        check('DK-BUILD-RECORD', validation.get(spec['build_key']) in
              (None, sha256(build_json.read_bytes())),
              {'report': validation.get(spec['build_key']), 'build_json': sha256(build_json.read_bytes())}),
    ]


def check_bundle(bundle, kind='framebuffer'):
    spec = BUNDLES[kind]
    expected_files = bundle_files(kind)
    checks = []
    bundle = Path(bundle)
    if not bundle.is_dir():
        return [check('DK-BUNDLE-FILES', False, f'{bundle} is not a directory')], None
    try:
        files = tree_hashes(bundle)
    except KitError as error:
        return [check('DK-BUNDLE-FILES', False, str(error))], None
    checks.append(check('DK-BUNDLE-FILES', set(files) == expected_files, sorted(files)))
    try:
        info = plistlib.loads((bundle / 'Contents/Info.plist').read_bytes())
        source = plistlib.loads(spec['info'].read_bytes())
    except (OSError, plistlib.InvalidFileException) as error:
        checks.append(check('DK-BUNDLE-PLIST', False, f'Info.plist: {error}'))
        return checks, files
    checks.append(check('DK-BUNDLE-PLIST', info == source and info.get('CFBundleIdentifier') == spec['identifier'],
                        f'equal to {spec["info"].relative_to(ROOT)}' if info == source else
                        sorted(k for k in set(info) | set(source) if info.get(k) != source.get(k))))
    executable = bundle / 'Contents/MacOS' / spec['executable']
    header = executable.read_bytes()[:32] if executable.is_file() else b''
    if len(header) == 32:
        magic, cpu, _subtype, kind = struct.unpack('<4I', header[:16])
        macho = (magic, cpu, kind) == (0xFEEDFACF, 0x01000007, 11)
        details = {'magic': hex(magic), 'cputype': hex(cpu), 'filetype': kind}
    else:
        macho, details = False, 'no Mach-O header'
    checks.append(check('DK-MACHO', macho, details))
    return checks, files


# ---------------------------------------------------------------------------
# Base kit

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
        if Path(path).name.startswith('BigSurfDisplay'):
            raise KitError(f'base Kernel.Add already has {path}')
    for info_path in (base / 'Kexts').glob('*.kext/Contents/Info.plist') if (base / 'Kexts').is_dir() else []:
        identifier = plistlib.loads(info_path.read_bytes()).get('CFBundleIdentifier')
        if identifier in BUNDLE_IDS:
            raise KitError(f'base kit already carries {identifier}: {info_path.parent.parent.name}')
    return base, meta, config, config_bytes


def base_files(base):
    """Hashes of the parts of the base a kit consists of (a deploy record also holds esp-before.tar etc.)."""
    out = {}
    for item in BASE_ITEMS:
        path = base / item
        if path.is_dir():
            out.update({f'{item}/{k}': v for k, v in tree_hashes(path).items()})
        elif path.is_file():
            out[item] = sha256(path.read_bytes())
    return out


def newest_deploy(deploys):
    """(record name, config sha256) of the newest private/deploys/ record, or None when there is none."""
    deploys = Path(deploys)
    records = sorted(p for p in deploys.iterdir() if (p / 'config.plist').is_file()) if deploys.is_dir() else []
    if not records:
        return None
    return records[-1].name, sha256((records[-1] / 'config.plist').read_bytes())


def check_installed(base_config_bytes, deploys, force_base):
    """DK-BASE-INSTALLED: the base config is what the newest deploy record put on the ESP."""
    newest = newest_deploy(deploys)
    mine = sha256(base_config_bytes)
    if newest is None:
        return check('DK-BASE-INSTALLED', force_base, {'deploys': str(deploys), 'newest': None, 'forced': force_base,
                                                       'why': 'no deploy record to compare with'})
    ok = newest[1] == mine
    details = {'deploys': str(deploys), 'newest': newest[0], 'newest_config_sha256': newest[1],
               'base_config_sha256': mine, 'forced': bool(force_base and not ok)}
    if not ok:
        details['why'] = (f'the newest deploy record {newest[0]} installed config {newest[1][:16]}, the base is '
                          f'{mine[:16]}: another kit (Lane D or another lane) was installed on top of this base. '
                          f'Prepare from --base-kit {Path(deploys) / newest[0]} (its kexts are on the ESP), or pass '
                          '--force-base after checking surface.py status; stage-display.py install re-checks the ESP')
    return check('DK-BASE-INSTALLED', ok or force_base, details)


def is_xe(entry):
    return isinstance(entry, dict) and Path(entry.get('BundlePath', '')).name.startswith('BigSurfXe')


def _git(repo, *argv):
    done = subprocess.run(['git', '-C', str(repo)] + list(argv), capture_output=True)
    return done.stdout if done.returncode == 0 else None


def contract_sources(input_files, commits=XE_CONTRACT_COMMITS, repo=ROOT):
    """(ok, details): for each commit, every file it changed that `input_files` ({path: sha256}, build-xe.py
    build.json) lists must hash to that file at the commit, at a later commit on HEAD, or to the current working-tree
    file. The last case permits a provenance-recorded commit-ready kit before its source commit is created."""
    details, ok = [], True
    for commit in commits:
        full = (_git(repo, 'rev-parse', '--verify', '--quiet', commit + '^{commit}') or b'').decode().strip()
        if not full or _git(repo, 'merge-base', '--is-ancestor', full, 'HEAD') is None:
            details.append({'commit': commit, 'problem': 'not a commit on HEAD\'s history'})
            ok = False
            continue
        changed = (_git(repo, 'diff-tree', '--no-commit-id', '--name-only', '-r', full) or b'').decode().split()
        listed = [path for path in changed if path in input_files]
        files = []
        for path in listed:
            later = (_git(repo, 'log', '--format=%H', f'{full}..HEAD', '--', path) or b'').decode().split()
            allowed = {}
            for rev in [full] + later:
                blob = _git(repo, 'show', f'{rev}:{path}')
                if blob is not None:
                    allowed[sha256(blob)] = rev[:12]
            working = Path(repo) / path
            if working.is_file():
                digest = sha256(working.read_bytes())
                if digest not in allowed:
                    allowed[digest] = 'working-tree'
            match = allowed.get(input_files[path])
            files.append({'path': path, 'build_sha256': input_files[path], 'matches': match})
            ok = ok and match is not None
        if not listed:
            ok = False
        details.append({'commit': full[:12], 'files': files,
                        'problem': None if listed and all(f['matches'] for f in files) else
                        ('the build lists none of the files this commit changed' if not listed else
                         'a source predates this commit (or is not committed)')})
    return ok, details


def xe_contract_check(base, base_config, base_config_bytes, xe_manifest=None, repo=ROOT):
    """DK-XE-CONTRACT (ram-early-xe): the base is a prepare-xe-kit.py --boot-profile ram kit whose BigSurfXe
    entry is kept, built from sources that contain XE_CONTRACT_COMMITS."""
    path = Path(xe_manifest) if xe_manifest is not None else Path(base).parent / 'manifest.json'
    details = {'xe_manifest': str(path), 'rule': 'the base is the kit/ of a tools/prepare-xe-kit.py --boot-profile '
               'ram output whose BigSurfXe build contains ' + ' '.join(XE_CONTRACT_COMMITS)}
    problems = []
    try:
        manifest = json.loads(path.read_text())
    except (OSError, ValueError) as error:
        return check('DK-XE-CONTRACT', False, dict(details, problems=[f'no xe kit manifest: {error}']))
    if manifest.get('tool') != XE_KIT_TOOL or manifest.get('schema') != 1:
        problems.append(f'{path} is not a {XE_KIT_TOOL} schema 1 manifest')
    if manifest.get('boot_profile') != 'ram':
        problems.append(f'xe kit boot_profile {manifest.get("boot_profile")!r}, want \'ram\' (prepare-xe-kit.py '
                        '--boot-profile ram)')
    if manifest.get('staged_config_sha256') != sha256(base_config_bytes):
        problems.append('the base config is not the xe kit\'s staged config')
    entry = manifest.get('entry') or {}
    enabled = [e['BundlePath'] for e in base_config['Kernel']['Add'] if is_xe(e) and e.get('Enabled')]
    if enabled != [entry.get('BundlePath')]:
        problems.append(f'enabled BigSurfXe entries {enabled}, want exactly the xe kit\'s {entry.get("BundlePath")!r}')
    build = manifest.get('build') or {}
    executable = Path(base) / 'Kexts' / str(entry.get('BundlePath')) / 'Contents/MacOS/BigSurfXe'
    binary = sha256(executable.read_bytes()) if executable.is_file() else None
    if binary is None or binary != build.get('binary_sha256'):
        problems.append(f'Kexts/{entry.get("BundlePath")} binary {binary} is not the xe kit\'s '
                        f'{build.get("binary_sha256")}')
    build_json = Path(build.get('build_json') or '')
    info = {}
    if not build_json.is_file() or sha256(build_json.read_bytes()) != build.get('build_json_sha256'):
        problems.append(f'build.json {build_json} missing or not the one the xe kit recorded')
    else:
        info = json.loads(build_json.read_text())
        if info.get('pass') is not True or info.get('candidate_only') is not True:
            problems.append('the xe build did not pass (or is not a candidate)')
    sources_ok, sources = contract_sources(info.get('input_files') or {}, repo=repo) if info else (False, [])
    if info and not sources_ok:
        problems.append('the xe build does not contain ' + ' '.join(XE_CONTRACT_COMMITS))
    details.update({'xe_kit': manifest.get('name'), 'kext': entry.get('BundlePath'), 'profile': manifest.get('profile'),
                    'boot_profile': manifest.get('boot_profile'), 'binary_sha256': binary,
                    'build_json': str(build_json), 'stage_profile': info.get('stage_profile'),
                    'input_digest': info.get('input_digest'), 'commits': sources, 'problems': problems})
    return check('DK-XE-CONTRACT', not problems, details)


def kext_entry(kext_name, name, variant='ram-early'):
    kind = KIT_VARIANTS[variant]
    executable = BUNDLES[kind['bundle']]['executable']
    return {'Arch': 'x86_64', 'BundlePath': kext_name,
            'Comment': f'{executable} {kind["what"]} ({name}); inert without {kind["inert"]}',
            'Enabled': True, 'ExecutablePath': f'Contents/MacOS/{executable}', 'MaxKernel': '25.6.99',
            'MinKernel': '25.6.0', 'PlistPath': 'Contents/Info.plist'}


def config_boot_args(config):
    for values in ((config.get('NVRAM') or {}).get('Add') or {}).values():
        if isinstance(values, dict) and 'boot-args' in values:
            return values['boot-args']
    return None


def firmware_resolution(config):
    """OpenCore UEFI.Output.Resolution as (width, height), or None (Max/empty/other): the GOP mode the RAM scanout
    and the #44 framebuffer keep (#43 baseline)."""
    value = ((config.get('UEFI') or {}).get('Output') or {}).get('Resolution')
    match = RESOLUTION_RE.match(value or '')
    return {'value': value, 'width': int(match.group(1)) if match else None,
            'height': int(match.group(2)) if match else None}


def ocvalidate(validator, config_path, log_path):
    done = subprocess.run([str(validator), str(config_path)], capture_output=True, text=True)
    log_path.write_text(done.stdout + done.stderr)
    if done.returncode:
        raise KitError(f'ocvalidate rejected {config_path}; output in {log_path}')
    return 'passed'


def copy_base(base, dest):
    dest.mkdir(parents=True)
    for item in BASE_ITEMS:
        path = base / item
        if path.is_dir():
            shutil.copytree(path, dest / item, symlinks=False)
        elif path.is_file():
            shutil.copy2(path, dest / item)


def kit_texts(variant, kext_name, base_name, mode_value, plan):
    """kit.json description and expectations for one kit variant."""
    arms = ' '.join(plan['required'])
    never = 'never with bigsurfxe=1, never -v. Owner present. No hardware acceptance claimed.'
    if variant == 'ram-early':
        return (f'BigSurfDisplayEarly #36 R2-B early RAM redirect candidate {kext_name} on {base_name}; inert without '
                f'{arms}; IONDRV stays the framebuffer, on the RAM block; {never}',
                ['Without bigsurf-ram=3: base kit behaviour unchanged (BigSurfDisplayEarly declines in probe)',
                 f'With {arms}: BigSurfDisplayEarly BigSurfRamScanout=redirected, result 0, before IONDRV starts; '
                 'then one IONDRVFramebuffer whose console base is the RAM block (BigSurfRamScanoutPhysical), '
                 f'inherited mode {mode_value}, black until the console or WindowServer redraws; no FIFO underrun',
                 'Refused before the flip: nothing changed (IONDRV on BAR2 as the base). After the flip, a failure '
                 'flips back (rolled-back) or keeps everything (failed-retained): roll back to the baseline',
                 'Stop on failed-retained, a black screen after WindowServer starts, a hang or any GPU config read '
                 'over 1 ms; no sleep, stress, unload or mode change'])
    if variant == 'ram-early-xe':
        return (f'BigSurfDisplayEarly #102 early RAM redirect with BigSurfXe, candidate {kext_name} on {base_name}; '
                f'inert without {arms}; IONDRV stays the framebuffer, on the RAM block; BigSurfXe opens GFX0 after '
                f'DisplayEarly yields it; never -v. Owner present. No hardware acceptance claimed.',
                ['Without bigsurf-ram=3: base kit behaviour unchanged (BigSurfDisplayEarly declines in probe)',
                 'With the ram-early tokens but bigsurfxe=1 without bigsurf-ram-xe=1: refused-bigsurfxe-armed, '
                 'nothing changed (IONDRV on BAR2)',
                 f'With {arms}: BigSurfRamScanout=redirected, result 0, BigSurfRamScanoutProviderOpen=yielded, '
                 'PowerIdle true, Contract 1, PatIndex 3; one IONDRVFramebuffer on the RAM block (inherited mode '
                 f'{mode_value}); BigSurfXe armed-idle',
                 'tools/test-gpu-xe.py remote --ram-scanout then runs the stages: S2 ram-scanout=redirected, '
                 'scan-full=1, pat-xe-match=1, tlbto-guard=ram; pat-*-mismatches 0 after 4, 5 and U close; '
                 'pat-hold=ok in S6; gt-resets 0',
                 'Stop on held, a -1030 or -1018 stage failure, failed-retained, a black screen, a hang or any GPU '
                 'config read over 1 ms; no sleep, stress, unload or mode change'])
    return (f'BigSurfDisplay #36 probe-only candidate {kext_name} on {base_name}; inert without '
            f'bigsurf-display-probe=1|2; IONDRV stays the framebuffer (no bigsurf-display); {never}',
            ['Without bigsurf-display-probe: base kit behaviour unchanged',
             f'With {arms}: IONDRVFramebuffer stays the only framebuffer; the probe class publishes the plane match, '
             'PTE check, PAT and DMA decision and the policy it would request; no plane write',
             'Level 2 adds bind, verify, unbind and verify-cleared in the GGTT window, still no plane write',
             'Stop on any refusal or PTE/PAT/DMA surprise; rollback: remove the boot-arg'])


def prepare(validation, base_kit, name, serial, output, build=None, validator=OCVALIDATE, deploys=DEPLOYS,
            force_base=False, boot_args=None, variant='ram-early', probe_level=1, without_xe=False, with_xe=False,
            xe_manifest=None, tlbto=None, repo=ROOT, resolution=None):
    """Check inputs, write the kit to `output` (must not exist) and return the manifest."""
    if variant not in KIT_VARIANTS:
        raise KitError(f'variant {variant!r}: one of {", ".join(KIT_VARIANTS)}')
    kind = KIT_VARIANTS[variant]
    contract = kind.get('with_xe', False)
    if contract != bool(with_xe):
        raise KitError('--with-xe belongs to (and is required by) the ram-early-xe variant')
    if with_xe and without_xe:
        raise KitError('--with-xe and --without-xe exclude each other')
    if (tlbto is not None) != contract:
        raise KitError('--tlbto keep|drop belongs to (and is required by) the ram-early-xe variant')
    if not NAME_RE.match(name):
        raise KitError('name: letters, digits, underscores and hyphens')
    if not SERIAL_RE.match(serial):
        raise KitError('serial: three digits (<bundle>-NNN.kext)')
    output = Path(output).resolve()
    if output.exists():
        raise KitError(f'output must not exist: {output}')
    validator = Path(validator)
    if not validator.is_file() or not validator.stat().st_mode & 0o111:
        raise KitError(f'ocvalidate is mandatory and not executable: {validator}')
    spec = BUNDLES[kind['bundle']]
    report, report_path = load_validation(validation)
    info, build_json = load_build(build if build is not None else Path(validation) / spec['candidate'])
    bundle = build_json.parent / f'{spec["executable"]}.kext'
    base, base_meta, base_config, base_config_bytes = load_base(base_kit)
    for root in (base, bundle.resolve(), build_json.parent, report_path.parent):
        if output == root or output.is_relative_to(root) or root.is_relative_to(output):
            raise KitError('output must be separate from the validation, the build and the base kit')
    executable = bundle / 'Contents/MacOS' / spec['executable']
    binary = executable.read_bytes() if executable.is_file() else b''
    checks = check_inputs(report, info, build_json, sha256(binary), variant)
    bundle_checks, bundle_files = check_bundle(bundle, kind['bundle'])
    checks += bundle_checks
    checks.append(check_installed(base_config_bytes, deploys, force_base))
    # The kit's own base: the installed config, minus BigSurfXe when asked (nothing else changes).
    kit_base = plistlib.loads(base_config_bytes)
    xe_entries = [e for e in kit_base['Kernel']['Add'] if is_xe(e)]
    if without_xe:
        if not xe_entries:
            raise KitError('--without-xe: the base has no BigSurfXe Kernel.Add entry')
        kit_base['Kernel']['Add'] = [e for e in kit_base['Kernel']['Add'] if not is_xe(e)]
    enabled_xe = [e['BundlePath'] for e in kit_base['Kernel']['Add'] if is_xe(e) and e.get('Enabled')]
    if contract:
        checks.append(xe_contract_check(base, base_config, base_config_bytes, xe_manifest, repo))
    else:
        checks.append(check('DK-NO-XE', not kind['no_xe'] or not enabled_xe,
                            {'without_xe': without_xe, 'removed': [e['BundlePath'] for e in xe_entries]
                             if without_xe else [], 'enabled_xe': enabled_xe,
                             'rule': 'an early-bundle kit carries no enabled BigSurfXe (it refuses a loaded '
                                     'BigSurfXe); prepare with --without-xe'}))
    config_value = config_boot_args(base_config)
    checks.append(check('DK-BOOTARGS', 'bigsurfxe=1' not in (config_value or '').split(),
                        {'config_value': config_value,
                         'rule': 'the base config NVRAM boot-args must not carry bigsurfxe=1 (a display boot never '
                                 'with Lane D armed); uninstall Lane D or prepare from a base without it'}))
    tool = stage_tool()
    # #46: the GOP mode of the staged config (the base's unless --resolution changes it) and its window.
    base_mode = firmware_resolution(base_config)
    staged_resolution = resolution if resolution is not None else base_mode['value']
    if resolution is not None:
        kit_base.setdefault('UEFI', {}).setdefault('Output', {})['Resolution'] = resolution
    window = None
    try:
        window = tool['ggtt_window'](resolution=staged_resolution)
    except tool['StageError'] as error:
        window_error = str(error)
    else:
        window_error = None
    checks.append(check('DK-RESOLUTION', window is not None,
                        {'base': base_mode['value'], 'staged': staged_resolution, 'window': window,
                         'error': window_error, 'supported': list(tool['RESOLUTIONS']),
                         'rule': 'a supported GOP mode whose RAM block (frame + one page) fits the planned window'}))
    failed = [c for c in checks if not c['pass']]
    if failed:
        raise KitError('refused: ' + json.dumps(failed, indent=1, default=str))
    planned = boot_args if boot_args is not None else config_value
    try:
        plan = tool['boot_args_plan'](planned, mode=kind['mode'], probe_level=probe_level, tlbto=tlbto,
                                      window=window)
        tlbto_variants = {choice: tool['boot_args_plan'](planned, mode=kind['mode'], tlbto=choice, window=window)
                          for choice in ('keep', 'drop')} if contract else None
    except tool['StageError'] as error:
        raise KitError(str(error)) from None
    kext_name = f'{spec["executable"]}-{serial}.kext'
    before = base_files(base)
    if f'Kexts/{kext_name}/Contents/Info.plist' in before:
        raise KitError(f'base kit already has Kexts/{kext_name}')

    entry = kext_entry(kext_name, name, variant)
    staged = plistlib.loads(plistlib.dumps(kit_base))
    staged['Kernel']['Add'].append(entry)
    output.mkdir(parents=True)
    kit = output / 'kit'
    copy_base(base, kit)
    dropped_kexts = set()
    if without_xe and (kit / 'Kexts').is_dir():
        for bundle_dir in sorted((kit / 'Kexts').glob('BigSurfXe*.kext')):
            dropped_kexts |= {f'Kexts/{bundle_dir.name}/{k}' for k in tree_hashes(bundle_dir)}
            shutil.rmtree(bundle_dir)
    shutil.copytree(bundle, kit / 'Kexts' / kext_name)
    if tree_hashes(kit / 'Kexts' / kext_name) != bundle_files or tree_hashes(bundle) != bundle_files:
        raise KitError('bundle changed while copying')
    with (kit / 'config.plist').open('wb') as stream:
        plistlib.dump(staged, stream, sort_keys=False)

    written = plistlib.loads((kit / 'config.plist').read_bytes())
    matches = [i for i, value in enumerate(written['Kernel']['Add']) if value == entry]
    if matches != [len(written['Kernel']['Add']) - 1]:
        raise KitError(f'staged config must end with exactly one {spec["executable"]} entry')
    written['Kernel']['Add'].pop()
    if written != kit_base:
        raise KitError(f'staged config changes more than the {spec["executable"]} Kernel.Add entry')
    without = plistlib.loads(base_config_bytes)
    without['Kernel']['Add'] = [e for e in without['Kernel']['Add'] if not (without_xe and is_xe(e))]
    if resolution is not None:
        without.setdefault('UEFI', {}).setdefault('Output', {})['Resolution'] = resolution
    if written != without:
        raise KitError('staged config differs from the base by more than the BigSurfXe entries removed and the '
                       'resolution')

    mode = firmware_resolution(written)
    description, expect = kit_texts(variant, kext_name, base_meta['name'], mode['value'], plan)
    kit_json = {'name': name, 'holder': HOLDER, 'risk': 'attended', 'description': description, 'expect': expect,
                'rollback': 'python3 -I tools/stage-display.py boot-args --disarm (owner applies), or '
                            'python3 -I tools/stage-display.py uninstall <this kit dir> (installs uninstall-kit/)',
                'base_kit': base_meta['name']}
    if resolution is not None and resolution != base_mode['value']:
        kit_json['description'] += (f' OpenCore UEFI.Output.Resolution {base_mode["value"]} -> {resolution} (#46: the '
                                    f'GOP mode, fixed for the boot; window {" ".join(window)}).')
    if without_xe:
        kit_json['description'] += (' BigSurfXe Kernel.Add entries removed from the base config ('
                                    + ', '.join(e['BundlePath'] for e in xe_entries) + '; bundles stay on the ESP).')
    (kit / 'kit.json').write_text(json.dumps(kit_json, indent=2) + '\n')
    after = tree_hashes(kit)
    expected_added = {f'Kexts/{kext_name}/{rel}' for rel in bundle_files}
    changed = sorted(p for p in before.keys() & after.keys() if before[p] != after[p])
    added, removed = sorted(after.keys() - before.keys()), sorted(before.keys() - after.keys())
    if set(changed) - {'config.plist', 'kit.json'} or set(added) != expected_added or set(removed) != dropped_kexts:
        raise KitError(f'kit file diff is outside the {spec["executable"]} bundle, config.plist and kit.json')

    uninstall = output / 'uninstall-kit'
    uninstall.mkdir()
    (uninstall / 'config.plist').write_bytes(base_config_bytes)
    if (base / 'Kexts').is_dir():
        shutil.copytree(base / 'Kexts', uninstall / 'Kexts')
    (uninstall / 'kit.json').write_text(json.dumps(
        {'name': f'{name}-uninstall', 'holder': HOLDER, 'risk': 'attended',
         'description': f'Base config of {base_meta["name"]} restored after {name}; {spec["executable"]} entry removed '
                        f'({kext_name} stays on the ESP, unused).',
         'expect': [f'As {base_meta["name"]}'], 'base_kit': base_meta['name']}, indent=2) + '\n')

    validation_result = {'kit': ocvalidate(validator, kit / 'config.plist', output / 'ocvalidate-kit.log'),
                         'uninstall': ocvalidate(validator, uninstall / 'config.plist',
                                                 output / 'ocvalidate-uninstall.log')}
    if base_files(base) != before:
        raise KitError('base kit changed during preparation')
    manifest = {
        'schema': 1, 'tool': 'tools/prepare-display-kit.py', 'created_utc': datetime.now(timezone.utc).isoformat(),
        'name': name, 'kext': kext_name, 'holder': HOLDER, 'risk': 'attended', 'issue': kind['issue'],
        'variant': variant, 'bundle': kind['bundle'], 'bundle_id': spec['identifier'], 'boot_mode': kind['mode'],
        'probe_level': probe_level if variant == 'probe' else None,
        'validation': {'report': str(report_path), 'report_sha256': sha256(report_path.read_bytes()),
                       'offline_verdict': report.get('offline_verdict'), 'counts': report.get('counts'),
                       'head': report.get('head')},
        'build': {'build_json': str(build_json), 'build_json_sha256': sha256(build_json.read_bytes()),
                  'variant': info.get('variant'), 'bundle': str(bundle.resolve()),
                  'binary_sha256': sha256(binary), 'bundle_files': bundle_files},
        'checks': checks,
        'base': {'path': str(base), 'name': base_meta['name'], 'files': before},
        'base_config_sha256': sha256(base_config_bytes),
        'staged_config_sha256': sha256((kit / 'config.plist').read_bytes()),
        'entry': entry,
        'firmware_resolution': mode,
        'base_firmware_resolution': base_mode,
        'resolution': {'requested': resolution, 'staged': staged_resolution, 'window': window,
                       'ram_bytes': tool['scanout_bytes'](mode['width'], mode['height'])
                       if mode['width'] and mode['height'] else None},
        'allowlist': [f'add Kexts/{kext_name}/', 'append one Kernel.Add entry', 'replace kit.json']
                     + (['remove the BigSurfXe* Kernel.Add entries and Kexts/BigSurfXe*'] if without_xe else [])
                     + ([f'set UEFI.Output.Resolution {base_mode["value"]} -> {resolution}']
                        if resolution is not None else []),
        'without_xe': {'requested': without_xe, 'removed_entries': [e for e in xe_entries] if without_xe else []},
        'with_xe': {'requested': bool(with_xe), 'kept_entries': [e for e in xe_entries] if with_xe else [],
                    'contract_commits': list(XE_CONTRACT_COMMITS) if with_xe else []},
        'changed_files': changed, 'added_files': added, 'removed_files': removed,
        'boot_args': {'config_value': config_value, 'planned_from': 'given' if boot_args is not None else 'config',
                      'required': plan['required'],
                      'forbidden': (['bigsurfxe=1 without bigsurf-ram-xe=1'] if contract else ['bigsurfxe=1'])
                      + ['-v', 'bigsurf-gpu-test=*'] + {
                          'ram-early-xe': ['bigsurf-display=*', 'bigsurf-display-probe=*',
                                           'other bigsurf-ram/bigsurf-ggtt-* values', 'tlbto_us=0 added by the plan'],
                          'ram-early': ['bigsurf-display=*', 'bigsurf-display-probe=*',
                                        'other bigsurf-ram/bigsurf-ggtt-* values'],
                          'probe': ['bigsurf-display=*', 'bigsurf-ram=*', 'other bigsurf-ggtt-* values']}[kind['mode']],
                      'proposed': plan['proposed'], 'added': plan['added'], 'removed': plan['removed'],
                      'command': plan['command'],
                      'tlbto': plan.get('tlbto'),
                      'tlbto_variants': {k: {f: v[f] for f in ('proposed', 'added', 'removed', 'command', 'tlbto')}
                                         for k, v in tlbto_variants.items()} if tlbto_variants else None,
                      'how': f'NVRAM boot-args override the config; python3 -I tools/stage-display.py boot-args '
                             f'--mode {kind["mode"]} --resolution {staged_resolution}'
                             + (f' --probe-level {probe_level}' if variant == 'probe' else '')
                             + (' --tlbto keep|drop' if contract else '')
                             + ' prints the diff from the live value, the owner applies it with tools/surface.py '
                             'boot-args. The config value is not changed (an NVRAM reset boots without the opt-in).'},
        'ocvalidate': {'path': str(validator), 'result': validation_result},
        'hardware_qualified': False, 'surface_accessed': False,
    }
    manifest['kit_files'] = tree_hashes(output, skip=('manifest.json',))
    (output / 'manifest.json').write_text(json.dumps(manifest, indent=2, default=str) + '\n')
    return manifest


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--validation', type=Path, required=True,
                        help='tools/test-display.py output directory (report.json, candidate/)')
    parser.add_argument('--build', type=Path, help='build-display.py output or its build.json (default: '
                                                   '<validation>/candidate)')
    parser.add_argument('--base-kit', type=Path, required=True,
                        help='kit to add BigSurfDisplayEarly to: the kit installed on the ESP now (a kit directory or '
                             'the newest private/deploys/ record)')
    parser.add_argument('--name', required=True, help='kit name, e.g. display-36-ram-early-215')
    parser.add_argument('--serial', required=True, help='three digits: Kexts/BigSurfDisplayEarly-NNN.kext')
    parser.add_argument('--output', type=Path, required=True, help='new directory (holds kit/ and uninstall-kit/)')
    parser.add_argument('--ocvalidate', type=Path, default=OCVALIDATE)
    parser.add_argument('--deploys', type=Path, default=DEPLOYS, help='install records to compare the base with')
    parser.add_argument('--force-base', action='store_true',
                        help='prepare although the base is not the newest deploy record')
    parser.add_argument('--variant', choices=tuple(KIT_VARIANTS), required=True,
                        help='ram-early (#36 R2-B early redirect), probe (#36 K5 probe-only) or ram-early-xe (#102, '
                             'with BigSurfXe: --with-xe --tlbto); each carries the early bundle')
    parser.add_argument('--probe-level', type=int, choices=(1, 2), default=1,
                        help='probe variant: the bigsurf-display-probe level the boot-args plan uses')
    parser.add_argument('--without-xe', action='store_true',
                        help='remove the base config\'s BigSurfXe* Kernel.Add entries from the kit (required for a '
                             'probe kit on a base that carries BigSurfXe); the uninstall kit restores the base')
    parser.add_argument('--with-xe', action='store_true',
                        help='ram-early-xe (#102): keep the base\'s BigSurfXe Kernel.Add entry; the base is a '
                             'prepare-xe-kit.py --boot-profile ram kit/ (DK-XE-CONTRACT)')
    parser.add_argument('--xe-manifest', type=Path,
                        help='with --with-xe: the xe kit\'s manifest.json (default: <base-kit>/../manifest.json)')
    parser.add_argument('--tlbto', choices=('keep', 'drop'),
                        help='ram-early-xe, required: the manifest\'s planned boot-args keep or drop the live '
                             'tlbto_us=* token (both variants are recorded; tlbto_us=0 is never added)')
    parser.add_argument('--resolution', choices=tuple(stage_tool()['RESOLUTIONS']),
                        help='#46: set OpenCore UEFI.Output.Resolution in the kit (the GOP mode DisplayEarly moves '
                             'to RAM) and plan the matching GGTT window; default: keep the base\'s')
    parser.add_argument('--boot-args', dest='boot_args',
                        help='the live NVRAM boot-args (surface.py status) to plan from (default: the config value)')
    args = parser.parse_args(argv)
    try:
        manifest = prepare(args.validation, args.base_kit, args.name, args.serial, args.output, args.build,
                           args.ocvalidate, args.deploys, args.force_base, args.boot_args, args.variant,
                           args.probe_level, args.without_xe, args.with_xe, args.xe_manifest, args.tlbto,
                           resolution=args.resolution)
    except KitError as error:
        raise SystemExit(f'prepare-display-kit: {error}')
    print(json.dumps({'kit': str(Path(args.output).resolve() / 'kit'), 'kext': manifest['kext'],
                      'variant': manifest['variant'], 'boot_mode': manifest['boot_mode'],
                      'binary_sha256': manifest['build']['binary_sha256'],
                      'staged_config_sha256': manifest['staged_config_sha256'],
                      'firmware_resolution': manifest['firmware_resolution']['value'],
                      'boot_args_proposed': manifest['boot_args']['proposed'],
                      'boot_args_command': manifest['boot_args']['command'],
                      'install': f'python3 -I tools/stage-display.py install {args.output}'}, indent=2))
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
