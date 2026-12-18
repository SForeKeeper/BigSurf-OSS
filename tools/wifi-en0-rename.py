#!/usr/bin/env python3 -I
"""#553: make the BE201 (BigSurfWiFi) interface en0 on the Surface.

configd's InterfaceNamer names each interface from /Library/Preferences/SystemConfiguration/
NetworkInterfaces.plist at boot (name = IOInterfaceNamePrefix + IOInterfaceUnit, IOPathMatch ends in
the BSD name); network services refer to the BSD name in preferences.plist
(NetworkServices:<UUID>:Interface:DeviceName, and per-interface settings under
Sets:<SET>:Network:Interface:<name>). This tool reads both files as they are found, maps every entry
by MAC address and bus, and writes:

- the BE201 entry (the one whose IOMACAddress is --wifi-mac, on the BigSurfWiFi path, IOBuiltin true)
  gets unit 0; every other entry keeps its relative order and takes units 1, 2, ...;
- in each renamed entry only BSD Name, IOInterfaceUnit and the IOPathMatch suffix change;
- in preferences.plist only the DeviceNames and Interface keys of renamed interfaces change, so each
  service follows its device and the service order (UUIDs) stays as it is: wired stays first.

The guard refuses a file it cannot map unambiguously: no or several BE201 entries, a MAC on two
entries, an entry that is neither the BE201 nor on USB, a name that is not prefix+unit or not the
IOPathMatch suffix, any other reference to a renamed name in preferences.plist, a live interface
whose MAC differs from its entry, or files that changed between read and install.

    python3 -I tools/wifi-en0-rename.py plan --interfaces NI.plist --preferences P.plist --wifi-mac MAC --out DIR
    python3 -I tools/wifi-en0-rename.py apply --wifi-mac MAC --evidence DIR [--dry-run]
    python3 -I tools/wifi-en0-rename.py rollback --evidence DIR

apply and rollback act over ssh on the host in private/surface-access.json (sudo password piped).
apply keeps the first pre-rename files on the Surface as *.plist.before-553 (never overwritten);
rollback copies them back. Both take effect at the next boot; reboot right after.
"""
import argparse, base64, copy, hashlib, json, plistlib, runpy, shlex, sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
D = '/Library/Preferences/SystemConfiguration'
FILES = ('NetworkInterfaces', 'preferences')


class Refused(Exception):
    pass


def mac_bytes(text):
    parts = text.lower().split(':')
    if len(parts) != 6 or not all(len(p) == 2 for p in parts):
        raise SystemExit(f'not a MAC address: {text}')
    return bytes(int(p, 16) for p in parts)


def mac_text(data):
    return ':'.join(f'{b:02x}' for b in data)


def bus(entry):
    path = entry.get('IOPathMatch', '')
    if '/BigSurfWiFi/' in path:
        return 'bigsurfwifi'
    if '/XHCI@' in path and '/AppleUSB' in path:
        return 'usb'
    return 'other'


def describe(entry):
    return (f"{entry.get('BSD Name')} unit={entry.get('IOInterfaceUnit')} builtin={entry.get('IOBuiltin')} "
            f"mac={mac_text(entry.get('IOMACAddress', b''))} bus={bus(entry)}"
            f"{' hidden' if entry.get('HiddenInterface') else ''} "
            f"name={entry.get('SCNetworkInterfaceInfo', {}).get('UserDefinedName', '?')!r}")


def plan(interfaces, preferences, wifi_mac, live=None):
    """Returns (new_interfaces, new_preferences, renames {old: new}, listing lines). Raises Refused.
    live: {bsd name: mac bytes} of the interfaces present now, or None for an offline plan."""
    ni = plistlib.loads(interfaces)
    prefs = plistlib.loads(preferences)
    entries = ni.get('Interfaces') if isinstance(ni, dict) else None
    if not isinstance(entries, list) or not entries:
        raise Refused('NetworkInterfaces.plist has no Interfaces array')
    if not isinstance(prefs, dict) or not isinstance(prefs.get('NetworkServices'), dict):
        raise Refused('preferences.plist has no NetworkServices dictionary')
    listing = ['entries as found:'] + ['  ' + describe(e) for e in entries]
    macs, names = {}, {}
    for e in entries:
        mac, prefix, unit, name = e.get('IOMACAddress'), e.get('IOInterfaceNamePrefix'), e.get('IOInterfaceUnit'), e.get('BSD Name')
        if not isinstance(mac, bytes) or len(mac) != 6:
            raise Refused(f'entry {name} has no 6-byte IOMACAddress')
        if mac in macs:
            raise Refused(f'MAC {mac_text(mac)} is on two entries ({macs[mac]}, {name})')
        if prefix != 'en' or not isinstance(unit, int) or isinstance(unit, bool) or name != f'en{unit}':
            raise Refused(f'entry {name}: name is not en + IOInterfaceUnit ({prefix}, {unit})')
        if not str(e.get('IOPathMatch', '')).endswith('/' + name):
            raise Refused(f'entry {name}: IOPathMatch does not end in /{name}')
        if name in names:
            raise Refused(f'name {name} is on two entries')
        macs[mac], names[name] = name, e
    wifi = [e for e in entries if e['IOMACAddress'] == wifi_mac]
    if len(wifi) != 1:
        raise Refused(f'no entry has the BE201 MAC {mac_text(wifi_mac)}')
    w = wifi[0]
    if bus(w) != 'bigsurfwifi' or w.get('IOBuiltin') is not True:
        raise Refused(f'the BE201 MAC entry is not the built-in BigSurfWiFi interface: {describe(w)}')
    if [e for e in entries if bus(e) == 'bigsurfwifi'] != [w]:
        raise Refused('more than one entry is on the BigSurfWiFi path')
    others = [e for e in entries if e is not w]
    for e in others:
        if bus(e) != 'usb' or e.get('IOBuiltin') is not False:
            raise Refused(f'entry neither the BE201 nor a USB interface: {describe(e)}')
    if live is not None:
        for name, mac in live.items():
            if name in names and names[name]['IOMACAddress'] != mac:
                raise Refused(f'live {name} has MAC {mac_text(mac)}, its entry {mac_text(names[name]["IOMACAddress"])}')
        if live.get(w['BSD Name']) != wifi_mac:
            raise Refused(f"the BE201 is not live as {w['BSD Name']} (its entry's name)")
    if w['IOInterfaceUnit'] == 0:
        return interfaces, preferences, {}, listing + ['BE201 is already en0: nothing to change']
    units = {id(w): 0}
    for i, e in enumerate(sorted(others, key=lambda e: e['IOInterfaceUnit']), 1):
        units[id(e)] = i
    renames = {e['BSD Name']: f'en{units[id(e)]}' for e in entries if e['IOInterfaceUnit'] != units[id(e)]}
    new_ni = copy.deepcopy(ni)
    for e in new_ni['Interfaces']:
        old = e['BSD Name']
        if old in renames:
            new = renames[old]
            e['BSD Name'], e['IOInterfaceUnit'] = new, int(new[2:])
            e['IOPathMatch'] = e['IOPathMatch'][:-len(old)] + new
    new_ni['Interfaces'].sort(key=lambda e: e['IOInterfaceUnit'])  # configd keeps its list in unit order
    # preferences.plist: rename the known places, all at once (a swap), and refuse any other mention.
    new_prefs = copy.deepcopy(prefs)
    changed = []
    for uuid, service in new_prefs['NetworkServices'].items():
        iface = service.get('Interface') if isinstance(service, dict) else None
        if isinstance(iface, dict) and iface.get('DeviceName') in renames:
            changed.append(f"  service {uuid} ({service.get('UserDefinedName', '?')}): DeviceName "
                           f"{iface['DeviceName']} -> {renames[iface['DeviceName']]}")
            iface['DeviceName'] = renames[iface['DeviceName']]
    for set_id, s in (new_prefs.get('Sets') or {}).items():
        per = s.get('Network', {}).get('Interface') if isinstance(s, dict) else None
        if isinstance(per, dict) and any(k in renames for k in per):
            moved = {renames.get(k, k): v for k, v in per.items()}
            changed.append(f"  set {set_id}: Interface keys {sorted(k for k in per if k in renames)} renamed")
            per.clear(); per.update(moved)
    stray = []

    def walk(o, path, in_known):
        if isinstance(o, dict):
            for k, v in o.items():
                p = path + ':' + str(k)
                interface_key = len(path.split(':')) == 5 and path.split(':')[1] == 'Sets' and path.endswith(':Network:Interface')
                if k in renames and not interface_key:
                    stray.append(p)
                device = k == 'DeviceName' and path.startswith(':NetworkServices:') and path.endswith(':Interface')
                walk(v, p, device)
        elif isinstance(o, list):
            for i, v in enumerate(o):
                walk(v, f'{path}:{i}', False)
        elif isinstance(o, str) and o in renames and not in_known:
            stray.append(f'{path} = {o}')
    walk(prefs, '', False)
    if stray:
        raise Refused('preferences.plist mentions a renamed interface outside DeviceName/Interface keys: ' + '; '.join(stray))
    listing += ['renames: ' + ', '.join(f'{o} -> {n}' for o, n in sorted(renames.items()))]
    listing += ['entries after:'] + ['  ' + describe(e) for e in new_ni['Interfaces']]
    listing += ['preferences.plist:'] + (changed or ['  no service names a renamed interface'])
    order = []
    current = str(prefs.get('CurrentSet', '')).rsplit('/', 1)[-1]
    try:
        order = prefs['Sets'][current]['Network']['Global']['IPv4']['ServiceOrder']
    except (KeyError, TypeError):
        pass
    listing += [f'service order (unchanged): {order}']
    return (plistlib.dumps(new_ni, sort_keys=True), plistlib.dumps(new_prefs, sort_keys=True), renames, listing)


# ---------------- Surface side ----------------

def access():
    return json.loads((ROOT / 'private/surface-access.json').read_text())


def ssh(command, data=None, sudo=False, timeout=120):
    a = access()
    if sudo:
        command = "sudo -S -p '' /bin/sh -c " + shlex.quote(command)
        data = (a['sudo_password'] + '\n').encode() + (data or b'')
    r = runpy.run_path(str(Path(__file__).with_name('surface_transport.py')))['transport'](a).run(command, data, timeout)
    return r.returncode, r.stdout.decode(errors='replace'), r.stderr.decode(errors='replace')


def read_surface():
    rc, out, err = ssh(f'for f in {" ".join(FILES)}; do printf "%s " $f; base64 -i {D}/$f.plist; done', sudo=True)
    if rc:
        raise SystemExit(f'reading the plists failed ({rc}): {err.strip()}')
    files = {}
    for line in out.splitlines():
        name, _, data = line.partition(' ')
        if name in FILES:
            files[name] = base64.b64decode(data)
    rc, out, err = ssh("for i in $(ifconfig -l); do m=$(ifconfig $i 2>/dev/null | awk '/ether /{print $2}'); "
                       '[ -n "$m" ] && echo "$i $m"; done')
    live = {l.split()[0]: mac_bytes(l.split()[1]) for l in out.splitlines() if len(l.split()) == 2}
    if set(files) != set(FILES) or not live:
        raise SystemExit('could not read both plists and the live interfaces')
    return files, live


def sha(data):
    return hashlib.sha256(data).hexdigest()


def apply(args):
    out = Path(args.evidence); out.mkdir(parents=True, exist_ok=True)
    files, live = read_surface()
    for name, data in files.items():
        (out / f'{name}.plist.before').write_bytes(data)
    log = [f'live: ' + ', '.join(f'{n} {mac_text(m)}' for n, m in sorted(live.items()))]
    try:
        ni, prefs, renames, listing = plan(files['NetworkInterfaces'], files['preferences'], mac_bytes(args.wifi_mac), live)
    except Refused as r:
        (out / 'rename.txt').write_text('\n'.join(log + [f'#553 rename: GUARD STOP: {r}']) + '\n')
        print(f'#553 rename: GUARD STOP: {r}'); return 2
    new = {'NetworkInterfaces': ni, 'preferences': prefs}
    for name, data in new.items():
        (out / f'{name}.plist.after').write_bytes(data)
    log += listing + [f'{n}.plist sha256 before {sha(files[n])} after {sha(new[n])}' for n in FILES]
    if not renames:
        (out / 'rename.txt').write_text('\n'.join(log + ['#553 rename: already applied']) + '\n')
        print('#553 rename: already applied'); return 0
    if args.dry_run:
        (out / 'rename.txt').write_text('\n'.join(log + ['#553 rename: dry run, nothing written']) + '\n')
        print('\n'.join(log[-12:])); return 0
    tmp = '/tmp/bigsurf-553'
    for name, data in new.items():
        rc, _, err = ssh(f'mkdir -p {tmp} && cat > {tmp}/{name}.plist', data=data)
        if rc:
            raise SystemExit(f'upload failed: {err.strip()}')
    checks = ' '.join(f'{n}:{sha(files[n])}:{sha(new[n])}' for n in FILES)
    script = f'''set -u; D={D}; T={tmp}
for c in {checks}; do f=${{c%%:*}}; r=${{c#*:}}; b=${{r%%:*}}; a=${{r#*:}}
  [ "$(shasum -a 256 < $D/$f.plist | cut -c1-64)" = "$b" ] || {{ echo "REFUSED: $f.plist changed since it was read"; exit 3; }}
  [ "$(shasum -a 256 < $T/$f.plist | cut -c1-64)" = "$a" ] && plutil -lint -s $T/$f.plist || {{ echo "REFUSED: upload of $f.plist"; exit 4; }}
done
for f in {" ".join(FILES)}; do [ -e $D/$f.plist.before-553 ] || cp -p $D/$f.plist $D/$f.plist.before-553 || exit 5; done
for c in {checks}; do f=${{c%%:*}}; r=${{c#*:}}; b=${{r%%:*}}; a=${{r#*:}}; [ "$a" = "$b" ] && continue
  m=$(stat -f %Lp $D/$f.plist); cp $T/$f.plist $D/.$f.plist.553 && chown root:wheel $D/.$f.plist.553 &&
  chmod $m $D/.$f.plist.553 && mv -f $D/.$f.plist.553 $D/$f.plist || exit 6
done
rm -rf $T; shasum -a 256 $D/NetworkInterfaces.plist $D/preferences.plist $D/*.before-553; ls -l $D/NetworkInterfaces.plist $D/preferences.plist'''
    rc, stdout, err = ssh(script, sudo=True)
    log += ['install:', stdout.strip(), err.strip()]
    result = '#553 rename: APPLIED (takes effect at the next boot)' if rc == 0 else f'#553 rename: install refused ({rc})'
    (out / 'rename.txt').write_text('\n'.join(log + [result]) + '\n')
    print(result); print(stdout.strip())
    return 0 if rc == 0 else 2


def rollback(args):
    out = Path(args.evidence); out.mkdir(parents=True, exist_ok=True)
    script = f'''set -u; D={D}
for f in {" ".join(FILES)}; do [ -e $D/$f.plist.before-553 ] || {{ echo "no $f.plist.before-553"; exit 3; }}; done
for f in {" ".join(FILES)}; do cp -p $D/$f.plist.before-553 $D/.$f.plist.553 && mv -f $D/.$f.plist.553 $D/$f.plist || exit 4; done
shasum -a 256 $D/NetworkInterfaces.plist $D/preferences.plist $D/*.before-553'''
    rc, stdout, err = ssh(script, sudo=True)
    text = f'#553 rollback rc={rc} (takes effect at the next boot)\n{stdout.strip()}\n{err.strip()}\n'
    (out / 'rollback.txt').write_text(text); print(text, end='')
    return rc


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = p.add_subparsers(dest='command', required=True)
    a = sub.add_parser('plan'); a.add_argument('--interfaces', required=True); a.add_argument('--preferences', required=True)
    a.add_argument('--wifi-mac', required=True); a.add_argument('--out', required=True)
    b = sub.add_parser('apply'); b.add_argument('--wifi-mac', required=True); b.add_argument('--evidence', required=True)
    b.add_argument('--dry-run', action='store_true')
    c = sub.add_parser('rollback'); c.add_argument('--evidence', required=True)
    args = p.parse_args()
    if args.command == 'apply':
        return apply(args)
    if args.command == 'rollback':
        return rollback(args)
    try:
        ni, prefs, renames, listing = plan(Path(args.interfaces).read_bytes(), Path(args.preferences).read_bytes(),
                                           mac_bytes(args.wifi_mac))
    except Refused as r:
        print(f'GUARD STOP: {r}'); return 2
    out = Path(args.out); out.mkdir(parents=True, exist_ok=True)
    (out / 'NetworkInterfaces.plist').write_bytes(ni); (out / 'preferences.plist').write_bytes(prefs)
    print('\n'.join(listing)); return 0


if __name__ == '__main__':
    sys.exit(main())
