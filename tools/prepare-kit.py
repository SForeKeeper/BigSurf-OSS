#!/usr/bin/env python3
"""Make a tools/surface.py kit that adds kexts and their boot configuration to a base ESP. Run with python3 -I.

  --base DIR    the ESP the kit starts from: an EFI directory (OC/config.plist, OC/Kexts; what tools/surface.py
                pull writes under EFI/) or a kit (config.plist, Kexts/; private/baseline).
  --kext B      a built bundle (repeatable). It goes into the kit as <executable>-<suffix>.kext with one
                Kernel.Add entry; an enabled base entry with the same CFBundleIdentifier is disabled (the new
                build replaces it). The bundle is copied whole, so the licence and NOTICE files it carries in
                Contents/Resources go with it, and verified by hash.
  --disable ID  disable the base's enabled entries of bundle identifier ID (repeatable) and add nothing for it. A
                kit of --disable alone removes an OpenCore-injected kext, for example an ESP org.bigsurf.Audio before
                its AuxKC build is installed (tools/bigsurf.py install audio does this itself). Refused when the base
                enables no ID, or when an enabled bundle links ID.

Wi-Fi kits also carry the CNVi firmware patches for the USB port scopes and the Bluetooth GPIO restore flag.
--egpu-tunnel-roots marks the two integrated Thunderbolt root ports for IOPCIFamily resource allocation.
The kit is a tools/surface.py kit: kit.json, config.plist (the base config with these changes), and
Kexts/ holding only the new bundles (the ESP already has every other bundle the config enables). kit.json "loaded"
maps each new bundle identifier to its LC_UUID: what tools/bigsurf.py status checks after the reboot.

Refused: a bundle name that the base already has (on disk or as a BundlePath; give the build a new name); a bundle
that is not a thin x86_64 kext; an identifier outside --identifier; a dependency no enabled bundle provides, or
provides at an incompatible version; two enabled bundles with one identifier; cyclic dependencies; a base with an
enabled entry whose bundle is missing; base boot-args starting with a --refuse-boot-arg prefix; any change outside
the listed changes; ocvalidate failing. New entries go directly after the last bundle they depend on (Lilu plugins after
Lilu, VoodooInput consumers after VoodooInput) and before anything that depends on them; one that depends on
nothing takes the place of the entry it replaces (else the end), moved up before its first consumer. --order-after
ID=DEP adds an ordering that is no link (DEP must come before ID when both are enabled; the touch and Type Cover
drivers use VoodooInput's services without linking it). --personality-set ID:IOCLASS:KEY=JSON sets a key of that
bundle's personalities of that IOClass in the copied Info.plist, as --personality-off does for false.
"""
import argparse
import hashlib
import json
import pathlib
import plistlib
import re
import runpy
import shutil
import struct
import subprocess
import sys
import uuid as uuidlib

ROOT = pathlib.Path(__file__).resolve().parent.parent
OCVALIDATE = ROOT / 'build/oc/Utilities/ocvalidate/ocvalidate'
NAME = re.compile(r'[A-Za-z0-9][A-Za-z0-9_.-]{0,79}')
MH_MAGIC_64, CPU_X86_64, MH_KEXT_BUNDLE = 0xfeedfacf, 0x01000007, 11
LC_UUID = 0x1b


class KitError(Exception):
    pass


def sha256(path):
    digest = hashlib.sha256()
    with open(path, 'rb') as stream:
        for block in iter(lambda: stream.read(1 << 20), b''):
            digest.update(block)
    return digest.hexdigest()


def hashes(root):
    out = {}
    for path in sorted(pathlib.Path(root).rglob('*')):
        if path.is_symlink():
            raise KitError(f'symbolic link in a kit input: {path}')
        if path.is_file():
            out[path.relative_to(root).as_posix()] = sha256(path)
    return out


def macho_uuid(data):
    """The LC_UUID of a thin x86_64 MH_KEXT_BUNDLE, or a KitError naming what it is instead."""
    if len(data) < 32:
        raise KitError('truncated Mach-O header')
    magic, cpu, _, kind, ncmds, _, _, _ = struct.unpack('<8I', data[:32])
    if (magic, cpu, kind) != (MH_MAGIC_64, CPU_X86_64, MH_KEXT_BUNDLE):
        raise KitError('not a thin x86_64 MH_KEXT_BUNDLE')
    offset = 32
    for _ in range(ncmds):
        cmd, size = struct.unpack('<II', data[offset:offset + 8])
        if cmd == LC_UUID:
            return str(uuidlib.UUID(bytes=data[offset + 8:offset + 24])).upper()
        if size < 8:
            break
        offset += size
    raise KitError('no LC_UUID')


def version(value):
    parts = tuple(int(x) for x in re.findall(r'\d+', str(value))[:4])
    return parts + (0,) * (4 - len(parts))


def base_layout(base):
    """(config.plist, Kexts directory) of an EFI directory or a kit."""
    base = pathlib.Path(base)
    if (base / 'OC/config.plist').is_file():
        return base / 'OC/config.plist', base / 'OC/Kexts'
    if (base / 'config.plist').is_file():
        return base / 'config.plist', base / 'Kexts'
    raise KitError(f'{base} is neither an EFI directory (OC/config.plist) nor a kit (config.plist)')


def read_plist(path):
    try:
        return plistlib.loads(pathlib.Path(path).read_bytes())
    except (OSError, plistlib.InvalidFileException, ValueError) as e:
        raise KitError(f'cannot read {path}: {e}')


def safe_rel(value):
    rel = pathlib.PurePosixPath(value)
    if not value or rel.is_absolute() or '..' in rel.parts:
        raise KitError(f'unsafe BundlePath {value!r} in the base config')
    return rel


def candidate(path, identifiers, libraries, forbid_libraries, require_files):
    """(Info.plist dict, file hashes, LC_UUID) of a built bundle after its identity checks."""
    path = pathlib.Path(path)
    info = read_plist(path / 'Contents/Info.plist')
    identifier, executable = info.get('CFBundleIdentifier'), info.get('CFBundleExecutable')
    if not identifier or not executable or pathlib.PurePosixPath(executable).name != executable or executable in ('.', '..'):
        raise KitError(f'{path}: Info.plist lacks a safe CFBundleIdentifier or CFBundleExecutable')
    if identifiers and identifier not in identifiers:
        raise KitError(f'{path}: bundle identifier {identifier} is not one of {", ".join(sorted(identifiers))}')
    binary = path / 'Contents/MacOS' / executable
    if not binary.is_file():
        raise KitError(f'{path}: executable Contents/MacOS/{executable} is missing')
    try:
        uuid = macho_uuid(binary.read_bytes())
    except KitError as e:
        raise KitError(f'{binary}: {e}')
    linked = info.get('OSBundleLibraries') or {}
    for lib, want in (libraries or {}).items():
        if linked.get(lib) != want:
            raise KitError(f'{identifier} must link {lib} {want} (it names {linked.get(lib, "nothing")})')
    for lib in forbid_libraries or ():
        if lib in linked:
            raise KitError(f'{identifier} links {lib}, which this kit refuses')
    for rel in require_files or ():
        if not (path / rel).is_file():
            raise KitError(f'{identifier} lacks {rel}')
    return info, hashes(path), uuid


def soft(info, order_after):
    """The identifiers ORDER_AFTER says INFO's bundle must follow (no link: no version or presence check)."""
    return list((order_after or {}).get(info.get('CFBundleIdentifier'), ()))


def placed_after(info, order_after):
    """What INFO's bundle must come after: the non-Apple bundles it links, then its order_after entries."""
    return list(dict.fromkeys([d for d in (info.get('OSBundleLibraries') or {}) if not d.startswith('com.apple.')] +
                              soft(info, order_after)))


def order(entries, infos):
    """ENTRIES (enabled Kernel.Add dicts in their order) after checking dependencies; refuses missing,
    incompatible, duplicate and cyclic ones. INFOS maps BundlePath to Info.plist."""
    ids = {}
    for e in entries:
        identifier = infos[e['BundlePath']].get('CFBundleIdentifier')
        if identifier in ids:
            raise KitError(f'two enabled bundles are {identifier}: {ids[identifier]["BundlePath"]} and {e["BundlePath"]}')
        ids[identifier] = e
    position = {}
    for i, e in enumerate(entries):
        info = infos[e['BundlePath']]
        for dep, required in (info.get('OSBundleLibraries') or {}).items():
            if dep.startswith('com.apple.'):
                continue
            if dep not in ids:
                raise KitError(f'{info["CFBundleIdentifier"]} needs {dep}, which no enabled bundle provides')
            provider = infos[ids[dep]['BundlePath']]
            low = provider.get('OSBundleCompatibleVersion', provider.get('CFBundleVersion', '0'))
            if not version(low) <= version(required) <= version(provider.get('CFBundleVersion', '0')):
                raise KitError(f'{info["CFBundleIdentifier"]} needs {dep} {required}; the kit has '
                               f'{provider.get("CFBundleVersion")} (compatible from {low})')
        position[info['CFBundleIdentifier']] = i
    return ids, position


def insert_at(add, entry, info, infos, replaced=None, order_after=None):
    """Index in ADD (the whole Kernel.Add list) for ENTRY: after the last enabled bundle it must follow (links or
    order_after), before the first enabled entry that must follow it. With nothing to follow it takes the place
    after REPLACED (the index of the entry it disables), else the end, moved up before its first consumer."""
    by_id = {infos[e['BundlePath']].get('CFBundleIdentifier'): i for i, e in enumerate(add)
             if e.get('Enabled') and e['BundlePath'] in infos}
    deps = [d for d in placed_after(info, order_after) if d in by_id]
    after = max((by_id[d] for d in deps), default=-1)
    consumers = [i for i, e in enumerate(add) if e.get('Enabled') and e['BundlePath'] in infos and
                 info['CFBundleIdentifier'] in placed_after(infos[e['BundlePath']], order_after)]
    if deps:
        index = after + 1
    else:
        index = replaced + 1 if replaced is not None else len(add)
        if consumers:
            index = min(index, min(consumers))
    if consumers and min(consumers) < index:
        raise KitError(f'{info["CFBundleIdentifier"]} must come after {", ".join(deps)} and before '
                       f'{add[min(consumers)]["BundlePath"]}, which the base orders the other way')
    return index


def kit_info(info, personality_off=(), personality_set=None):
    """INFO as the kit copies it: PERSONALITY_OFF keys set to false where a personality has them, PERSONALITY_SET
    ({identifier: {IOClass: {key: value}}}) applied to this bundle's personalities of that IOClass. Returns
    (info, changed)."""
    new = plistlib.loads(plistlib.dumps(info))
    sets = (personality_set or {}).get(info.get('CFBundleIdentifier'), {})
    for personality in (new.get('IOKitPersonalities') or {}).values():
        for key in personality_off:
            if key in personality:
                personality[key] = False
        personality.update(sets.get(personality.get('IOClass'), {}))
    return new, new != info


def prepare(base, kexts, name, output, *, suffix=None, holder, risk='attended', description='', expect=(),
            rollback=None, identifiers=None, libraries=None, forbid_libraries=(), refuse_boot_args=(),
            personality_off=(), personality_set=None, order_after=None, require_files=(), min_kernel='25.6.0',
            max_kernel='25.6.99', comment=None, ocvalidate=None, extra=None, disable=(), egpu_tunnel_roots=False):
    if not NAME.fullmatch(name) or (suffix is not None and not NAME.fullmatch(suffix)):
        raise KitError('name and suffix take only letters, digits, ".", "_" and "-"')
    if risk not in ('attended', 'unattended'):
        raise KitError('risk is attended or unattended')
    base, output = pathlib.Path(base).resolve(), pathlib.Path(output).resolve()
    kexts = [pathlib.Path(k).resolve() for k in kexts]
    disable = list(dict.fromkeys(disable))
    if not kexts and not disable:
        raise KitError('no --kext or --disable given')
    for tree in [base] + kexts:
        if output == tree or tree in output.parents or output in tree.parents:
            raise KitError(f'the output {output} must be new and outside {tree}')
    if output.exists():
        raise KitError(f'the output {output} exists; a kit is written once')
    validator = pathlib.Path(ocvalidate or OCVALIDATE)
    if not validator.is_file():
        raise KitError(f'ocvalidate is mandatory and {validator} is missing (python3 -I tools/bigsurf.py fetch opencore)')
    config_path, base_kexts = base_layout(base)
    base_before = hashes(base)
    original = read_plist(config_path)
    add = (original.get('Kernel') or {}).get('Add')
    if not isinstance(add, list) or not all(isinstance(e, dict) and 'BundlePath' in e for e in add):
        raise KitError(f'{config_path}: Kernel.Add is not a list of entries')
    for values in ((original.get('NVRAM') or {}).get('Add') or {}).values():
        args = values.get('boot-args', '') if isinstance(values, dict) else ''
        hits = [w for w in str(args).split() if any(w.startswith(p) for p in refuse_boot_args)]
        if hits:
            raise KitError(f'the base config sets boot-args {" ".join(hits)}; remove them from the base first')
    infos = {}
    for e in add:
        rel = safe_rel(e['BundlePath'])
        plist = base_kexts / rel / e.get('PlistPath', 'Contents/Info.plist')
        if plist.is_file():
            infos[e['BundlePath']] = read_plist(plist)
        elif e.get('Enabled'):
            raise KitError(f'the base enables {e["BundlePath"]}, which is not in {base_kexts}')
    present = {p.name for p in base_kexts.iterdir()} if base_kexts.is_dir() else set()
    config = plistlib.loads(plistlib.dumps(original))
    new_add = config['Kernel']['Add']
    added, disabled, loaded, seen = [], [], {}, set()
    for path in kexts:
        info, snapshot, uuid = candidate(path, identifiers, libraries, forbid_libraries, require_files)
        identifier, executable = info['CFBundleIdentifier'], info['CFBundleExecutable']
        if identifier in seen:
            raise KitError(f'{identifier} is given twice')
        seen.add(identifier)
        bundle = f'{executable}-{suffix or name}.kext'
        if bundle in present or any(e['BundlePath'] == bundle or e['BundlePath'].endswith('/' + bundle) for e in add):
            raise KitError(f'the base already has {bundle}; give the new build a new name')
        replaced = None
        for i, e in enumerate(new_add):
            if e.get('Enabled') and infos.get(e['BundlePath'], {}).get('CFBundleIdentifier') == identifier:
                e['Enabled'] = False
                disabled.append(e['BundlePath'])
                replaced = i if replaced is None else replaced
        info, rewritten = kit_info(info, personality_off, personality_set)
        entry = {'Arch': 'x86_64', 'BundlePath': bundle, 'Comment': comment or name, 'Enabled': True,
                 'ExecutablePath': f'Contents/MacOS/{executable}', 'MaxKernel': max_kernel, 'MinKernel': min_kernel,
                 'PlistPath': 'Contents/Info.plist'}
        infos[bundle] = info
        new_add.insert(insert_at(new_add, entry, info, infos, replaced, order_after), entry)
        added.append((path, bundle, info, snapshot, rewritten))
        loaded[identifier] = uuid
    unloaded = []
    for identifier in disable:   # disable-only: the base's enabled entries of IDENTIFIER, nothing added for them
        if identifier in seen:
            raise KitError(f'{identifier} is both added and disabled')
        hits = [e for e in new_add if e.get('Enabled') and
                infos.get(e['BundlePath'], {}).get('CFBundleIdentifier') == identifier]
        if not hits:
            raise KitError(f'the base enables no {identifier}; there is nothing to disable')
        for e in hits:
            e['Enabled'] = False
            disabled.append(e['BundlePath'])
        unloaded.append(identifier)
    enabled = [e for e in new_add if e.get('Enabled')]
    ids, position = order(enabled, infos)
    for e in enabled:
        for dep in placed_after(infos[e['BundlePath']], order_after):
            if dep in position and position[dep] > position[infos[e['BundlePath']]['CFBundleIdentifier']]:
                raise KitError(f'{e["BundlePath"]} comes before {ids[dep]["BundlePath"]}, which it links')
    # First verify the kext edits against the base. Wi-Fi's firmware dependency
    # goes into both single-component and combined kits prepared from older ESPs.
    check = plistlib.loads(plistlib.dumps(config))
    check['Kernel']['Add'] = [e for e in check['Kernel']['Add'] if e['BundlePath'] not in {a[1] for a in added}]
    for e in check['Kernel']['Add']:
        if e['BundlePath'] in disabled:
            e['Enabled'] = True
    if check != original:
        raise KitError('the kit config differs from the base outside the new Kernel.Add entries')
    acpi_changes = []
    root_changes = []
    if egpu_tunnel_roots:
        if 'org.bigsurf.BigSurfThunderbolt' not in ids:
            raise KitError('--egpu-tunnel-roots requires an enabled BigSurfThunderbolt')
        # IOPCIFamily 726.100.6 bridgeFinishProbe checks the ACPI-backed DT
        # entries before sizing windows. OpenCore supplies the marker on TRP0/TRP1.
        props = config['DeviceProperties'].setdefault('Add', {})
        for function in (0, 1):
            path = f'PciRoot(0x0)/Pci(0x7,0x{function:x})'
            node = props.setdefault(path, {})
            if 'PCI-Thunderbolt' not in node:
                node['PCI-Thunderbolt'] = bytes([1])
                root_changes.append(f'add PCI-Thunderbolt to {path}')
    if 'org.bigsurf.BigSurfWiFi' in loaded:
        patches = config['ACPI']['Patch']
        try:
            acpi_changes = runpy.run_path(str(ROOT / 'acpi/cnvi.py'))['add_reset_patches'](patches)
        except (OSError, ValueError) as error:
            raise KitError(f'CNVi reset firmware: {error}') from error
    output.mkdir(parents=True)
    try:
        (output / 'Kexts').mkdir()
        data = plistlib.dumps(config, sort_keys=False)
        (output / 'config.plist').write_bytes(data)
        for path, bundle, info, snapshot, rewritten in added:
            dest = output / 'Kexts' / bundle
            shutil.copytree(path, dest, symlinks=True)
            if hashes(path) != snapshot:
                raise KitError(f'{path} changed while it was copied')
            if rewritten:
                (dest / 'Contents/Info.plist').write_bytes(plistlib.dumps(info))
            got = hashes(dest)
            want = {k: v for k, v in snapshot.items() if not (rewritten and k == 'Contents/Info.plist')}
            if {k: v for k, v in got.items() if k in want} != want or set(got) != set(snapshot):
                raise KitError(f'{bundle} in the kit differs from {path}')
        result = subprocess.run([str(validator), str(output / 'config.plist')], capture_output=True, text=True)
        (output / 'ocvalidate.log').write_text(result.stdout + result.stderr)
        if result.returncode:
            raise KitError(f'ocvalidate rejected the kit config; see {output / "ocvalidate.log"}')
        if hashes(base) != base_before:
            raise KitError(f'{base} changed while the kit was made')
        meta = {'name': name, 'holder': holder, 'risk': risk,
                'description': description or '; '.join(
                    ([f'adds {", ".join(b for _, b, *_ in added)} to the base ESP'] if added else []) +
                    ([f'disables {", ".join(unloaded)} on the base ESP'] if unloaded else [])),
                'expect': list(expect) or [f'{i} loaded with UUID {u}' for i, u in loaded.items()] +
                                          [f'{i} not loaded from the ESP' for i in unloaded],
                'loaded': loaded, 'unloaded': unloaded,
                'rollback': rollback or 'install EFI/OC-fallback-1 from the OpenCore picker, or tools/surface.py '
                                        'restore',
                'base': {'path': str(base), 'config_sha256': sha256(config_path)},
                'added': [b for _, b, *_ in added], 'disabled': disabled}
        meta.update(extra or {})
        (output / 'kit.json').write_text(json.dumps(meta, indent=2) + '\n')
        manifest = {'format': 1, 'base_config_sha256': sha256(config_path),
                    'config_sha256': hashlib.sha256(data).hexdigest(),
                    'allowlist': [f'add Kexts/{b}/' for _, b, *_ in added] +
                                 ['add one Kernel.Add entry per bundle', 'disable replaced entries'] +
                                 [f'disable the entries of {i}' for i in unloaded] + acpi_changes + root_changes,
                    'files': hashes(output / 'Kexts'), 'ocvalidate': str(validator), 'ocvalidate_result': 'passed'}
        (output / 'manifest.json').write_text(json.dumps(manifest, indent=2, sort_keys=True) + '\n')
    except BaseException:
        shutil.rmtree(output, ignore_errors=True)
        raise
    return output, meta


def main(argv=None):
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('--base', type=pathlib.Path, default=ROOT / 'private/baseline')
    p.add_argument('--kext', type=pathlib.Path, action='append', default=[])
    p.add_argument('--disable', action='append', default=[], metavar='ID',
                   help='disable the base\'s enabled entries of bundle identifier ID and add nothing for it '
                        '(repeatable; a kit may be disable-only)')
    p.add_argument('--name', required=True, help='kit name; also the bundle suffix unless --suffix')
    p.add_argument('--suffix', help='bundles go into the kit as <executable>-<suffix>.kext')
    p.add_argument('--output', type=pathlib.Path, required=True)
    p.add_argument('--holder', required=True, help='the lease holder the kit is installed for')
    p.add_argument('--egpu-tunnel-roots', action='store_true',
                   help='mark TRP0 and TRP1 as Thunderbolt tunnel roots for the macOS PCI allocator')
    p.add_argument('--risk', choices=('attended', 'unattended'), default='attended')
    p.add_argument('--description', default='')
    p.add_argument('--expect', action='append', default=[])
    p.add_argument('--rollback')
    p.add_argument('--comment', help='Kernel.Add Comment (default: the kit name)')
    p.add_argument('--identifier', action='append', help='allowed bundle identifier (repeatable)')
    p.add_argument('--library', action='append', default=[], metavar='ID=VERSION',
                   help='each bundle must link ID at exactly VERSION')
    p.add_argument('--forbid-library', action='append', default=[])
    p.add_argument('--refuse-boot-arg', action='append', default=[], metavar='PREFIX')
    p.add_argument('--personality-off', action='append', default=[], metavar='KEY',
                   help='set this IOKitPersonalities key to false in the copied Info.plist')
    p.add_argument('--personality-set', action='append', default=[], metavar='ID:IOCLASS:KEY=JSON',
                   help='set KEY to the JSON value in ID\'s personalities of IOCLASS in the copied Info.plist')
    p.add_argument('--order-after', action='append', default=[], metavar='ID=DEP',
                   help='DEP must come before ID in Kernel.Add when both are enabled (an ordering that is no link)')
    p.add_argument('--require-file', action='append', default=[], metavar='REL',
                   help='file each bundle must carry, such as Contents/Resources/LICENCE.x')
    p.add_argument('--min-kernel', default='25.6.0')
    p.add_argument('--max-kernel', default='25.6.99')
    p.add_argument('--ocvalidate', type=pathlib.Path, default=OCVALIDATE)
    a = p.parse_args(argv)
    try:
        libraries = dict(item.split('=', 1) for item in a.library)
    except ValueError:
        p.error('--library takes ID=VERSION')
    personality_set, order_after = {}, {}
    try:
        for item in a.personality_set:
            target, value = item.split('=', 1)
            identifier, ioclass, key = target.split(':')
            personality_set.setdefault(identifier, {}).setdefault(ioclass, {})[key] = json.loads(value)
        for item in a.order_after:
            identifier, dep = item.split('=', 1)
            order_after.setdefault(identifier, []).append(dep)
    except ValueError:
        p.error('--personality-set takes ID:IOCLASS:KEY=JSON and --order-after ID=DEP')
    try:
        out, _ = prepare(a.base, a.kext, a.name, a.output, suffix=a.suffix, holder=a.holder, risk=a.risk,
                         description=a.description, expect=a.expect, rollback=a.rollback,
                         identifiers=set(a.identifier or ()), libraries=libraries,
                         forbid_libraries=a.forbid_library, refuse_boot_args=a.refuse_boot_arg,
                         personality_off=a.personality_off, personality_set=personality_set,
                         order_after=order_after, require_files=a.require_file,
                         min_kernel=a.min_kernel, max_kernel=a.max_kernel, comment=a.comment, ocvalidate=a.ocvalidate,
                         disable=a.disable, egpu_tunnel_roots=a.egpu_tunnel_roots)
    except KitError as e:
        print(f'prepare-kit: {e}', file=sys.stderr)
        return 1
    print(out)
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
