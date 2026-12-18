#!/usr/bin/env python3
"""Derive the hibernation kit variant (#681 H1.1, #609; #436) from a tools/surface.py kit. Run with python3 -I.

Never contacts the Surface and installs nothing. The output kit is the base kit plus
  - HibernationFixup.kext (release zip pinned below, the refs.lock `hibernationfixup` source) as the
    Kernel.Add entry right after Lilu.kext: it copies IOHibernateRTCVariables to NVRAM when the RTC
    has no extended bank and keeps PCI memory space on during the dehibernate restore
    (refs/hibernationfixup HibernationFixup/kern_hbfx.cpp:73-109, 565-603);
  - Misc.Boot.HibernateMode NVRAM and HibernateSkipsPicker false;
  - with --power-key-kext, the enabled PlatformButtons entry pointing at a build of
    tools/build-lpss-buttons.py --enable-input --enable-power-key (#436): a press sends the native
    power key, which macOS turns into a system sleep, and an armed Surface (`surface.py hibernate arm`,
    hibernatemode 25) hibernates on it;
  - with --staging (while hibernation is staged, #681), HibernationFixup's debug log boot-arg -hbfxdbg
    once in the config's NVRAM.Add boot-args. Without --staging (the settled everyday configuration) any
    -hbfxdbg the base carries is removed. Live boot-args are NVRAM's: OpenCore writes NVRAM.Add only for a
    variable that is not set, so a staging run also sets -hbfxdbg with surface.py boot-args (kit.json
    boot_args_note) and the settled configuration's boot-args leave it out.
Nothing else in config.plist changes; the check below compares the two configs key by key. Sleep stays
disabled after install: the kit alone does not start a hibernation, `hibernate arm` does, and the
framebuffers allow system sleep only under boot-arg bigsurf-s4=1 (H1.2) and the platform expert only with
S0 or S3, which a firmware with S4 and S5 alone gets from boot-arg acpi=0x1000000 (#940); the owner sets
both with surface.py boot-args.
"""
import argparse
import copy
import hashlib
import json
from pathlib import Path
import plistlib
import shutil
import subprocess
import sys
import tempfile
import zipfile

ROOT = Path(__file__).resolve().parents[1]
OCVALIDATE = ROOT / 'build/oc/Utilities/ocvalidate/ocvalidate'
HBFX_ZIP = ROOT / 'downloads/HibernationFixup-1.5.4-RELEASE.zip'
# acidanthera/HibernationFixup release 1.5.4 (tag 99c056dc); the refs.lock commit 86a5f8a is that tag
# plus one project-file change.
HBFX_SHA256 = '89f50c5118e664d981d36b8f2b61e02c91ee6f33a7dfb089be890a4231e3b8ae'
HBFX_BUNDLE = 'as.lvs1974.HibernationFixup'
HBFX_KEXT = 'HibernationFixup.kext'
BUTTONS_BUNDLE = 'org.bigsurf.PlatformButtons'
BUTTONS_PERSONALITY = 'Surface platform buttons'
HIBERNATE_MODE = 'NVRAM'
BOOT_ARGS_GUID = '7C436110-AB2A-4BBB-A880-FE41995C9F82'
BOOT_ARGS_PATH = f'NVRAM.Add.{BOOT_ARGS_GUID}.boot-args'
HBFX_DEBUG_ARG = '-hbfxdbg'  # HibernationFixup debug logging (refs/hibernationfixup kern_start.cpp)
ACPI_S0_ARG = 'acpi=0x1000000'  # tools/surface.py ACPI_S0_ARG: the platform expert allows system sleep (#940)


class KitError(Exception):
    pass


def sha256(data):
    return hashlib.sha256(data).hexdigest()


def entry_name(entry):
    return Path(entry.get('BundlePath', '')).name if isinstance(entry, dict) else ''


def hbfx_entry():
    return {'Arch': 'x86_64', 'BundlePath': HBFX_KEXT, 'Comment': 'HibernationFixup 1.5.4 (#681 H1.1)',
            'Enabled': True, 'ExecutablePath': 'Contents/MacOS/HibernationFixup', 'MaxKernel': '',
            'MinKernel': '', 'PlistPath': 'Contents/Info.plist'}


def check_base(config):
    """Refuses a base config that cannot carry hibernation or already does."""
    entries = (config.get('Kernel') or {}).get('Add')
    if not isinstance(entries, list):
        raise KitError('Kernel.Add is not an array')
    lilu = [i for i, e in enumerate(entries) if entry_name(e) == 'Lilu.kext' and e.get('Enabled')]
    if len(lilu) != 1:
        raise KitError('the base config needs exactly one enabled Lilu.kext entry')
    if any(entry_name(e).startswith('HibernationFixup') for e in entries):
        raise KitError('the base config already has a HibernationFixup entry')
    boot = (config.get('Misc') or {}).get('Boot') or {}
    if boot.get('HibernateMode', 'None') != 'None':
        raise KitError(f"the base config already sets Misc.Boot.HibernateMode {boot.get('HibernateMode')}")
    quirks = (config.get('Booter') or {}).get('Quirks') or {}
    # A relocation block excludes hibernation; a discarded hibernate map breaks the resume
    # (refs/opencorepkg Docs/Configuration.tex:1494-1499).
    for key in ('AllowRelocationBlock', 'DiscardHibernateMap'):
        if quirks.get(key):
            raise KitError(f'Booter.Quirks.{key} is true; hibernation needs it false')
    # Boot-variable routing keeps the Boot0082/BootNext the kernel writes inside OpenCore
    # (Docs/Configuration.tex:9290-9298).
    if not ((config.get('UEFI') or {}).get('Quirks') or {}).get('RequestBootVarRouting'):
        raise KitError('UEFI.Quirks.RequestBootVarRouting is false')
    return lilu[0]


def buttons_identity(info):
    """(bundle id, EnableButtonInput, EnablePowerKeyInput) of a PlatformButtons Info.plist."""
    personality = (info.get('IOKitPersonalities') or {}).get(BUTTONS_PERSONALITY) or {}
    return (info.get('CFBundleIdentifier'), personality.get('EnableButtonInput') is True,
            personality.get('EnablePowerKeyInput') is True)


def with_hbfx_debug(boot_args, staging):
    """BOOT_ARGS with -hbfxdbg once when STAGING, without it otherwise; other tokens keep their order."""
    tokens = [t for t in boot_args.split() if t != HBFX_DEBUG_ARG]
    return ' '.join(tokens + ([HBFX_DEBUG_ARG] if staging else []))


def hibernate_config(config, power_key_name=None, staging=False):
    """The base config with HibernationFixup after Lilu, HibernateMode NVRAM, -hbfxdbg in
    NVRAM.Add boot-args only when STAGING and, given POWER_KEY_NAME, the enabled PlatformButtons
    entry pointing at that bundle."""
    lilu = check_base(config)
    out = copy.deepcopy(config)
    boot_vars = (out.get('NVRAM') or {}).get('Add', {}).get(BOOT_ARGS_GUID)
    if staging and not isinstance(boot_vars, dict):
        boot_vars = out.setdefault('NVRAM', {}).setdefault('Add', {}).setdefault(BOOT_ARGS_GUID, {})
    if isinstance(boot_vars, dict) and (staging or 'boot-args' in boot_vars):
        current = boot_vars.get('boot-args', '')
        if not isinstance(current, str):
            raise KitError(f'{BOOT_ARGS_PATH} is not a string')
        boot_vars['boot-args'] = with_hbfx_debug(current, staging)
    entries = out['Kernel']['Add']
    if power_key_name:
        buttons = [e for e in entries if entry_name(e).startswith('PlatformButtons') and e.get('Enabled')]
        if len(buttons) != 1:
            raise KitError('--power-key-kext needs exactly one enabled PlatformButtons entry in the base config')
        buttons[0]['BundlePath'] = power_key_name
        buttons[0]['Comment'] = (buttons[0].get('Comment', '') + ' native power key (#436)').strip()
    entries.insert(lilu + 1, hbfx_entry())
    boot = out.setdefault('Misc', {}).setdefault('Boot', {})
    boot['HibernateMode'] = HIBERNATE_MODE
    boot['HibernateSkipsPicker'] = False
    return out


def config_changes(base, staged):
    """Every leaf that differs between two configs, as dotted paths; Kernel.Add is compared
    by entry."""
    out = []

    def walk(a, b, path):
        if isinstance(a, dict) and isinstance(b, dict):
            for key in sorted(set(a) | set(b)):
                walk(a.get(key, '<absent>'), b.get(key, '<absent>'), f'{path}.{key}' if path else key)
        elif path == 'Kernel.Add' and isinstance(a, list) and isinstance(b, list):
            rest = list(b)
            for entry in a:
                if entry in rest:
                    rest.remove(entry)
                else:
                    out.append(f'Kernel.Add changed {entry_name(entry)}')
            out.extend(f'Kernel.Add added {entry_name(e)}' for e in rest)
        elif a != b:
            out.append(path)
    walk(base, staged, '')
    return out


def allowed_changes(power_key_name, old_buttons):
    allowed = {'Misc.Boot.HibernateMode', 'Misc.Boot.HibernateSkipsPicker', f'Kernel.Add added {HBFX_KEXT}',
               BOOT_ARGS_PATH}
    if power_key_name:
        allowed |= {f'Kernel.Add changed {old_buttons}', f'Kernel.Add added {power_key_name}'}
    return allowed


def unpack_hbfx(archive, dest):
    data = Path(archive).read_bytes()
    if sha256(data) != HBFX_SHA256:
        raise KitError(f'{archive} is not the pinned HibernationFixup 1.5.4 release (sha256 {sha256(data)[:16]})')
    with zipfile.ZipFile(archive) as z, tempfile.TemporaryDirectory() as tmp:
        names = [n for n in z.namelist() if n.startswith(HBFX_KEXT + '/')]
        for name in names:
            if '..' in Path(name).parts or name.startswith('/'):
                raise KitError(f'unsafe path in {archive}: {name}')
        z.extractall(tmp, names)
        bundle = Path(tmp) / HBFX_KEXT
        info = plistlib.loads((bundle / 'Contents/Info.plist').read_bytes())
        if info.get('CFBundleIdentifier') != HBFX_BUNDLE:
            raise KitError(f"{archive} holds {info.get('CFBundleIdentifier')}, not {HBFX_BUNDLE}")
        shutil.copytree(bundle, dest / HBFX_KEXT)
    return info.get('CFBundleVersion')


def ocvalidate(validator, config_path, log_path):
    done = subprocess.run([str(validator), str(config_path)], capture_output=True, text=True)
    log_path.write_text(done.stdout + done.stderr)
    if done.returncode:
        raise KitError(f'ocvalidate rejected {config_path}; output in {log_path}')


def prepare(base, name, output, power_key_kext=None, hbfx_zip=HBFX_ZIP, validator=OCVALIDATE, staging=False):
    base, output = Path(base).resolve(), Path(output).resolve()
    if output.exists():
        raise KitError(f'output must not exist: {output}')
    if not Path(validator).is_file():
        raise KitError(f'ocvalidate is mandatory: {validator}')
    if sha256(Path(hbfx_zip).read_bytes()) != HBFX_SHA256:
        raise KitError(f'{hbfx_zip} is not the pinned HibernationFixup 1.5.4 release')
    meta = json.loads((base / 'kit.json').read_text())
    config = plistlib.loads((base / 'config.plist').read_bytes())
    power_key_name = old_buttons = None
    if power_key_kext:
        power_key_kext = Path(power_key_kext).resolve()
        identity = buttons_identity(plistlib.loads((power_key_kext / 'Contents/Info.plist').read_bytes()))
        if identity != (BUTTONS_BUNDLE, True, True):
            raise KitError(f'{power_key_kext} is not a PlatformButtons build with input and the power key '
                           f'enabled (bundle, EnableButtonInput, EnablePowerKeyInput = {identity})')
        binary = (power_key_kext / 'Contents/MacOS/PlatformButtons').read_bytes()
        power_key_name = f'PlatformButtons-pk-{sha256(binary)[:8]}.kext'
        old_buttons = next(entry_name(e) for e in config['Kernel']['Add']
                           if entry_name(e).startswith('PlatformButtons') and e.get('Enabled'))
    staged = hibernate_config(config, power_key_name, staging)
    changes = set(config_changes(config, staged))
    if changes - allowed_changes(power_key_name, old_buttons):
        raise KitError(f'config changes outside the allowlist: {sorted(changes)}')
    kit = output / 'kit'
    kexts = kit / 'Kexts'
    kexts.mkdir(parents=True)
    if (base / 'Kexts').is_dir():
        for bundle in sorted((base / 'Kexts').iterdir()):
            if bundle.is_dir():
                shutil.copytree(bundle, kexts / bundle.name, symlinks=True)
    # A base that carries its OpenCore.efi (r20: the #676 memory map fix the restore path runs through)
    # passes it on, so the hibernation kit installs the same OpenCore as its base.
    if (base / 'OpenCore.efi').is_file():
        shutil.copy2(base / 'OpenCore.efi', kit / 'OpenCore.efi')
    hbfx_version = unpack_hbfx(hbfx_zip, kexts)
    if power_key_name:
        shutil.copytree(power_key_kext, kexts / power_key_name, symlinks=True)
    (kit / 'config.plist').write_bytes(plistlib.dumps(staged))
    ocvalidate(validator, kit / 'config.plist', output / 'ocvalidate.log')
    description = (f"Hibernation variant of {meta['name']}: HibernationFixup {hbfx_version} after Lilu, "
                   f"Misc.Boot.HibernateMode {HIBERNATE_MODE}, HibernateSkipsPicker false"
                   + (f'; PlatformButtons with the native power key ({power_key_name}, #436)' if power_key_name else '')
                   + (f'; staging: {HBFX_DEBUG_ARG} in boot-args' if staging else f'; settled: no {HBFX_DEBUG_ARG}')
                   + '. Sleep stays disabled until surface.py hibernate arm.')
    kit_json = {'name': name, 'holder': 'H', 'risk': 'attended', 'description': description,
                'base_kit': meta['name'],
                'expect': ['HibernationFixup loaded (surface.py hibernate status)',
                           'ESP config HibernateMode NVRAM', 'SleepDisabled 1 until hibernate arm']
                + (['PlatformButtons PowerKeyAction native-power'] if power_key_name else []),
                'staging': staging,
                'boot_args_note': (f'bigsurf-s4=1 {HBFX_DEBUG_ARG} {ACPI_S0_ARG} for a hibernation staging run '
                                   '(H1.2, #681; #940), set with surface.py boot-args' if staging else
                                   f'bigsurf-s4=1 {ACPI_S0_ARG} for a hibernation run (H1.2; #940), set with '
                                   f'surface.py boot-args; no {HBFX_DEBUG_ARG} (staging only, #681)'),
                'rollback': f"fallback 1 ({meta['name']}) or python3 -I tools/surface.py install {base}"}
    (kit / 'kit.json').write_text(json.dumps(kit_json, indent=2) + '\n')
    files = {str(p.relative_to(kit)): sha256(p.read_bytes()) for p in sorted(kit.rglob('*')) if p.is_file()}
    (output / 'manifest.json').write_text(json.dumps(
        {'name': name, 'base': str(base), 'base_config_sha256': sha256((base / 'config.plist').read_bytes()),
         'config_changes': sorted(changes), 'hibernationfixup_zip_sha256': HBFX_SHA256,
         'power_key_kext': str(power_key_kext) if power_key_kext else None, 'staging': staging,
         'ocvalidate': 'passed',
         'installed': False, 'files': files}, indent=2) + '\n')
    return kit, sorted(changes)


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--base', type=Path, required=True, help='a tools/surface.py kit directory')
    parser.add_argument('--name', required=True)
    parser.add_argument('--output', type=Path, required=True, help='new directory; the kit goes in OUTPUT/kit')
    parser.add_argument('--power-key-kext', type=Path,
                        help='PlatformButtons.kext from tools/build-lpss-buttons.py --enable-input --enable-power-key')
    parser.add_argument('--staging', action='store_true',
                        help=f'a staging kit: {HBFX_DEBUG_ARG} in boot-args; without it any {HBFX_DEBUG_ARG} is removed')
    parser.add_argument('--hbfx-zip', type=Path, default=HBFX_ZIP)
    parser.add_argument('--ocvalidate', type=Path, default=OCVALIDATE)
    args = parser.parse_args(argv)
    try:
        kit, changes = prepare(args.base, args.name, args.output, args.power_key_kext, args.hbfx_zip, args.ocvalidate,
                               args.staging)
    except KitError as error:
        sys.exit(f'prepare-hibernate-kit: {error}')
    print(kit)
    print('config changes:', ', '.join(changes))


if __name__ == '__main__':
    main()
