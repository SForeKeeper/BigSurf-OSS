#!/usr/bin/env python3
"""Move the Surface to a new SMBIOS identity (Platform ID1-ID6). Run with python3 -I.

The identity (serial, MLB, hardware UUID, ROM) is a secret of the device: it lives in private/ only, and no
command here prints a value. They print the model and a short fingerprint (sha256 of the values, cut to 12
hex digits; the UUID is random, so the fingerprint does not lead back to them).

  mint --model MODEL --out private/identity/NAME.plist [--rom-from private/smbios.plist]
        Runs the pinned macserial (build/oc, config/inputs.lock opencore) for MODEL, keeps the first pair whose
        serial macserial's --info decodes as MODEL ("Valid: Possibly", no warning) and whose MLB --verify
        accepts, adds a new random SystemUUID and the ROM of --rom-from, and writes the file mode 0600. Refuses
        an existing file and a path outside private/identity/.
  kit --base DIR --identity FILE --name NAME [--holder LANE]
        A surface.py kit in private/kits/NAME whose config.plist is DIR's (a `surface.py pull` directory or a
        kit) with only PlatformInfo.Generic SystemProductName, SystemSerialNumber, MLB and SystemUUID taken from
        FILE; ROM must already match. ocvalidate must pass. kit.json marks it an identity change (risk attended);
        install it with `surface.py install KIT --identity-change`.
  system-type --base DIR --name NAME [--holder LANE]
        A surface.py kit in private/kits/NAME whose config.plist is DIR's with only build-efi.py's FADT
        Preferred_PM_Profile patch (8 -> 2, IODeviceTree:/ system-type 2, #903) appended to ACPI.Patch. Refuses
        a non-laptop model and a base that already carries the patch; ocvalidate must pass.
  seed-state --identity FILE --out private/identity/NAME.sh [--old private/smbios.plist] [--user USER]
             [--manifest MANIFEST] [--receipt]
        Writes the root script for `surface.py root-script`: it copies the booted UUID's
        /Library/Preferences/com.apple.PowerManagement.<UUID>.plist and the owner's ByHost display and ColorSync
        plists to the new UUID's names (an existing target is kept), and installs the one-shot LaunchDaemon
        org.bigsurf.identity-pmset, which at the first boot on the new UUID applies the provisioning manifest's
        pmset block (`pmset -a`, as tools/provision.py does), logs the readback to
        /Library/Logs/BigSurf/identity-pmset.log (reading a key powerd does not list yet again every 10 s for up
        to 2 min) and removes its plist once the readback matches. It refuses to
        run on any other booted UUID and while hibernation is armed. Nothing locks the session or reboots.
        --receipt runs the script on the host against doubles and records `surface.py helper-receipt` for it.
  baseline --out RUN_DIR
        Read-only, on the Surface: the ID1 reading list (identity values redacted) into RUN_DIR/baseline.json.
  compare BASELINE_DIR NEW_DIR [--identity FILE] [--model MODEL]
        The differences between two baseline collections: the ones the switch is expected to make (MODEL_CHANGES
        holds what a model brings beyond its identity), then the unexpected ones (exit 1 when there are any).
  fingerprint FILE|CONFIG...
        The model and fingerprint of identity files or config.plists, and the platform fingerprint `baseline`
        reads on a Surface booted with that identity (serial and the hardware UUID derived from SystemUUID).
"""
import argparse
import copy
import datetime
import hashlib
import importlib.util
import json
import os
import pathlib
import plistlib
import re
import secrets
import shlex
import shutil
import subprocess
import sys
import tempfile
import uuid

ROOT = pathlib.Path(__file__).resolve().parent.parent
TOOLS = ROOT / 'tools'
PRIVATE = ROOT / 'private'
IDENTITY_DIR = PRIVATE / 'identity'
KITS = PRIVATE / 'kits'
SMBIOS = PRIVATE / 'smbios.plist'
OC = ROOT / 'build/oc'
MACSERIAL = OC / 'Utilities/macserial/macserial'
OCVALIDATE = OC / 'Utilities/ocvalidate/ocvalidate'
ACCESS = PRIVATE / 'surface-access.json'
MANIFESTS = (PRIVATE / 'platform/provision-manifest.json', PRIVATE / 'platform/provision-manifest.local.json',
             ROOT / 'config/provision-manifest.template.json')   # tools/provision.py MANIFEST, LOCAL_MANIFEST, TEMPLATE
HIBERNATE_STATE = '/Users/Shared/bigsurf-hibernate-pmset.json'   # tools/surface.py HIBERNATE_STATE

# PlatformInfo.Generic keys that make up the identity (tools/bigsurf.py IDENTITY_KEYS), and the ones a kit changes.
IDENTITY_KEYS = ('SystemProductName', 'SystemSerialNumber', 'MLB', 'SystemUUID', 'ROM')
KIT_KEYS = ('SystemProductName', 'SystemSerialNumber', 'MLB', 'SystemUUID')
BOARD_IDS = {'iMac20,1': 'Mac-CFF7D910A743CAAF', 'MacBookPro16,1': 'Mac-E1008331FDC96864',
             'MacBookPro16,2': 'Mac-5F9802EFE386AA28', 'MacBookPro16,4': 'Mac-A61BADE1FDAD7B05'}
TARGET_MODEL = 'MacBookPro16,2'
PMSET_LABEL = 'org.bigsurf.identity-pmset'
BYHOST_DOMAINS = ('com.apple.windowserver.displays', 'com.apple.ColorSync*')
UUID_RE = re.compile(r'[0-9A-F]{8}-[0-9A-F]{4}-[0-9A-F]{4}-[0-9A-F]{4}-[0-9A-F]{12}')
USER_RE = re.compile(r'[a-z_][a-z0-9_.-]{0,31}')


class Refusal(Exception):
    pass


# ---------------------------------------------------------------- fingerprints

def _value(v):
    return v.hex() if isinstance(v, (bytes, bytearray)) else str(v)


def fingerprint(generic):
    """12 hex digits of sha256 over the identity values of a PlatformInfo.Generic dict (or an identity file);
    the same values give the same fingerprint, and it reveals none of them."""
    material = '\0'.join(f'{k}={_value(generic.get(k, ""))}' for k in IDENTITY_KEYS)
    return hashlib.sha256(('bigsurf-identity\0' + material).encode()).hexdigest()[:12]


# The namespace XNU hashes /efi/platform system-id under (refs/xnu/iokit/Kernel/IOPlatformExpert.cpp, x86_64 branch
# of IOPlatformExpertDevice::configure's UUID setup, lines 2255-2279).
HARDWARE_UUID_NAMESPACE = bytes.fromhex('2A061990D38D4440A139C497703765AC')


def hardware_uuid(system_uuid):
    """The IOPlatformUUID macOS reports for an OpenCore PlatformInfo SystemUUID. OpenCore stores the DataHub
    `system-id` as the UUID's 16 bytes in textual order (big endian; docs/Configuration.tex UseRawUuidEncoding:
    DataHub and NVRAM UUIDs are always big endian), and x86_64 XNU publishes the name-based SHA-1 UUID
    SHA1(namespace || system-id)[0:16] with version 5 and the RFC 4122 variant, upper case (libkern uuid_unparse).
    Every file name and check keyed by "the hardware UUID" (pmset and ByHost preferences) uses this value."""
    digest = bytearray(hashlib.sha1(HARDWARE_UUID_NAMESPACE + uuid.UUID(str(system_uuid)).bytes).digest()[:16])
    digest[6] = (digest[6] & 0x0F) | 0x50
    digest[8] = (digest[8] & 0x3F) | 0x80
    return str(uuid.UUID(bytes=bytes(digest))).upper()


def platform_fingerprint(serial, hardware_uuid):
    """12 hex digits of sha256 over the serial and hardware UUID as macOS reports them (IOPlatformExpertDevice),
    so a collection on the Surface can be matched against an identity file without holding its values."""
    material = f'{serial}\0{str(hardware_uuid).upper()}'
    return hashlib.sha256(('bigsurf-platform\0' + material).encode()).hexdigest()[:12]


def identity_platform_fingerprint(generic):
    """The platform fingerprint a Surface booted with this identity (an identity file or PlatformInfo.Generic)
    reports in `baseline`: the serial and the hardware UUID derived from SystemUUID."""
    return platform_fingerprint(generic.get('SystemSerialNumber', ''), hardware_uuid(generic['SystemUUID']))


def generic_of(config):
    """PlatformInfo.Generic of a config.plist (dict or bytes)."""
    if isinstance(config, (bytes, bytearray)):
        config = plistlib.loads(config)
    return (config or {}).get('PlatformInfo', {}).get('Generic', {}) or {}


def identity_of(config):
    """(model, fingerprint) of a config.plist (dict or bytes); model None when it names none."""
    generic = generic_of(config)
    return generic.get('SystemProductName'), fingerprint(generic)


def describe(config):
    model, fp = identity_of(config)
    return f'{model or "no model"} {fp}'


def config_diff(a, b, path=()):
    """Key paths (tuples) at which two plist values differ."""
    if isinstance(a, dict) and isinstance(b, dict):
        out = []
        for k in sorted(set(a) | set(b), key=str):
            if k not in a or k not in b:
                out.append(path + (k,))
            else:
                out.extend(config_diff(a[k], b[k], path + (k,)))
        return out
    return [] if a == b and type(a) is type(b) else [path]


def load_identity(path):
    path = pathlib.Path(path)
    data = plistlib.loads(path.read_bytes())
    missing = [k for k in IDENTITY_KEYS if k not in data]
    if missing:
        raise Refusal(f'{path} lacks {", ".join(missing)}')
    if not isinstance(data['ROM'], bytes) or len(data['ROM']) != 6:
        raise Refusal(f'{path}: ROM is not 6 bytes')
    if not UUID_RE.fullmatch(str(data['SystemUUID'])):
        raise Refusal(f'{path}: SystemUUID is not an upper-case UUID')
    return data


def under(path, parent):
    try:
        pathlib.Path(path).resolve().relative_to(pathlib.Path(parent).resolve())
        return True
    except ValueError:
        return False


def write_secret(path, data):
    """Write DATA to PATH mode 0600; refuses an existing file."""
    path = pathlib.Path(path)
    path.parent.mkdir(parents=True, exist_ok=True)
    os.chmod(path.parent, 0o700)
    fd = os.open(path, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600)
    with os.fdopen(fd, 'wb') as stream:
        stream.write(data)


# ---------------------------------------------------------------- mint

def quiet(command):
    """Run COMMAND; its output never reaches the terminal (it holds identity values)."""
    return subprocess.run(command, capture_output=True, text=True, timeout=60)


def candidates(macserial, model, num):
    result = quiet([str(macserial), '--model', model, '--num', str(num)])
    if result.returncode:
        raise Refusal(f'macserial --model {model} exited {result.returncode} (its output is withheld)')
    pairs = []
    for line in result.stdout.splitlines():
        if '|' in line:
            serial, mlb = (s.strip() for s in line.split('|', 1))
            pairs.append((serial, mlb))
    if not pairs:
        raise Refusal(f'macserial --model {model} printed no serial | MLB pair')
    return pairs


def serial_ok(macserial, serial, model):
    """macserial's own decoding: the serial is 12 characters, --info names MODEL on its Model line and says
    'Valid: Possibly', with no WARN or ERROR line."""
    if not re.fullmatch(r'[0-9A-Z]{12}', serial):
        return False
    result = quiet([str(macserial), '--info', serial])
    text = result.stdout + result.stderr
    if result.returncode or re.search(r'^\s*(WARN|ERROR)', text, re.M):
        return False
    fields = {}
    for line in text.splitlines():
        if ':' in line:
            key, value = line.split(':', 1)
            fields[key.strip()] = value.strip()
    names = fields.get('Model', '').split(' - ', 1)[-1].split()
    return fields.get('Valid') == 'Possibly' and model in names


def mlb_ok(macserial, mlb):
    if not re.fullmatch(r'[0-9A-Z]{17}', mlb):
        return False
    result = quiet([str(macserial), '--verify', mlb])
    text = result.stdout + result.stderr
    return (not result.returncode and 'Valid MLB checksum.' in text
            and not re.search(r'^\s*(WARN|ERROR)', text, re.M))


def mint(model, out, rom_from=None, macserial=None, num=8, identity_dir=None):
    """Write a new identity for MODEL to OUT; returns (model, fingerprint). Never prints a value."""
    rom_from, macserial = rom_from or SMBIOS, macserial or MACSERIAL
    identity_dir = identity_dir or IDENTITY_DIR
    out = pathlib.Path(out)
    if model not in BOARD_IDS:
        raise Refusal(f'{model} is not one of the models this plan knows: {", ".join(sorted(BOARD_IDS))}')
    if not under(out, identity_dir) or out.suffix != '.plist':
        raise Refusal(f'{out} is not a .plist under {identity_dir}; the identity stays in private/identity/')
    if out.exists() or out.is_symlink():
        raise Refusal(f'{out} exists; mint never overwrites an identity')
    if not pathlib.Path(macserial).is_file() or not os.access(macserial, os.X_OK):
        raise Refusal(f'{macserial} is missing or not executable (python3 -I tools/bigsurf.py inputs fetches build/oc)')
    old = load_identity(rom_from)
    for serial, mlb in candidates(macserial, model, num):
        if serial == old['SystemSerialNumber'] or mlb == old['MLB']:
            continue
        if serial_ok(macserial, serial, model) and mlb_ok(macserial, mlb):
            break
    else:
        raise Refusal(f'none of the {num} macserial candidates for {model} passed --info and --verify')
    new_uuid = str(uuid.uuid4()).upper()
    while new_uuid == str(old['SystemUUID']).upper():
        new_uuid = str(uuid.uuid4()).upper()
    identity = {'SystemProductName': model, 'SystemSerialNumber': serial, 'MLB': mlb,
                'SystemUUID': new_uuid, 'ROM': old['ROM']}
    write_secret(out, plistlib.dumps(identity))
    return model, fingerprint(identity)


# ---------------------------------------------------------------- kit

def base_config(base):
    base = pathlib.Path(base)
    for candidate in (base / 'EFI/OC/config.plist', base / 'config.plist'):
        if candidate.is_file():
            return candidate
    raise Refusal(f'{base} holds neither EFI/OC/config.plist (a surface.py pull) nor config.plist (a kit)')


def identity_config(base_bytes, identity):
    """BASE's config with only KIT_KEYS of PlatformInfo.Generic from IDENTITY; checked by diffing."""
    config = plistlib.loads(base_bytes)
    generic = generic_of(config)
    missing = [k for k in IDENTITY_KEYS if k not in generic]
    if missing:
        raise Refusal(f'the base config PlatformInfo.Generic lacks {", ".join(missing)}')
    if generic['ROM'] != identity['ROM']:
        raise Refusal('the identity file\'s ROM differs from the base config\'s; the switch keeps ROM (the BE201 MAC)')
    new = copy.deepcopy(config)
    new['PlatformInfo']['Generic'].update({k: identity[k] for k in KIT_KEYS})
    allowed = {('PlatformInfo', 'Generic', k) for k in KIT_KEYS}
    stray = [p for p in config_diff(config, new) if p not in allowed]
    if stray:
        raise Refusal(f'the kit config differs from the base outside the identity: {stray[:3]}')
    return new


def run_ocvalidate(validator, config_path, log_path):
    if not pathlib.Path(validator).is_file() or not os.access(validator, os.X_OK):
        raise Refusal(f'ocvalidate is mandatory and not executable: {validator}')
    result = subprocess.run([str(validator), str(config_path)], capture_output=True, text=True)
    log = result.stdout + result.stderr
    log_path.write_text(log)
    if result.returncode:
        raise Refusal(f'ocvalidate rejected {config_path}; output in {log_path}')
    return 'clean'


def kit(base, identity_path, name, holder='lane-a', kits=None, validator=None):
    kits, validator = kits or KITS, validator or OCVALIDATE
    if not re.fullmatch(r'[A-Za-z0-9][A-Za-z0-9._-]*', name):
        raise Refusal(f'kit name must be one plain directory name: {name!r}')
    out = pathlib.Path(kits) / name
    if out.exists():
        raise Refusal(f'{out} exists; give each kit a new name')
    identity = load_identity(identity_path)
    source = base_config(base)
    base_bytes = source.read_bytes()
    config = identity_config(base_bytes, identity)
    old_model, old_fp = identity_of(base_bytes)
    new_model, new_fp = identity_of(config)
    if old_fp == new_fp:
        raise Refusal('the identity file is the identity the base already carries')
    tmp = pathlib.Path(kits) / f'.{name}.tmp'
    shutil.rmtree(tmp, ignore_errors=True)
    tmp.mkdir(parents=True, mode=0o700)
    try:
        data = plistlib.dumps(config)
        write_secret(tmp / 'config.plist', data)
        result = run_ocvalidate(validator, tmp / 'config.plist', tmp / 'ocvalidate.log')
        meta = {'name': name, 'holder': holder, 'risk': 'attended',
                'description': f'identity change {old_model} {old_fp} -> {new_model} {new_fp}: PlatformInfo.Generic '
                               f'{", ".join(KIT_KEYS)} only, everything else as {source.resolve().relative_to(ROOT) if under(source, ROOT) else source}',
                'identity_change': {'from': {'model': old_model, 'fingerprint': old_fp},
                                    'to': {'model': new_model, 'fingerprint': new_fp},
                                    'board_id': BOARD_IDS.get(new_model)},
                'ocvalidate': result,
                'expect': [f'hw.model {new_model}, board-id {BOARD_IDS.get(new_model)}',
                           'pmset -g and pmset -g custom as before the switch (seed-state run first)',
                           'no newly loaded Apple kext']}
        (tmp / 'kit.json').write_text(json.dumps(meta, indent=2) + '\n')
        tmp.rename(out)
    except BaseException:
        shutil.rmtree(tmp, ignore_errors=True)
        raise
    return out, meta


def build_efi():
    spec = importlib.util.spec_from_file_location('identity_build_efi', TOOLS / 'build-efi.py')
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def system_type_config(base_bytes, efi=None):
    """BASE's config with only build-efi.py's FADT Preferred_PM_Profile patch appended to ACPI.Patch (#903)."""
    efi = efi or build_efi()
    config = plistlib.loads(base_bytes)
    model = generic_of(config).get('SystemProductName') or ''
    if not efi.laptop(model):
        raise Refusal(f'the base config is a {model or "model-less"} identity; system-type 2 is for laptop models only')
    patch = efi.pm_profile_patch()
    patches = config.get('ACPI', {}).get('Patch')
    if not isinstance(patches, list):
        raise Refusal('the base config has no ACPI.Patch list')
    if any(p.get('TableSignature') == patch['TableSignature'] and p.get('Find') == patch['Find']
           and p.get('Mask') == patch['Mask'] for p in patches):
        raise Refusal('the base config already carries the FADT Preferred_PM_Profile patch')
    new = copy.deepcopy(config)
    new['ACPI']['Patch'].append(patch)
    stray = [p for p in config_diff(config, new) if p != ('ACPI', 'Patch')]
    if stray:
        raise Refusal(f'the kit config differs from the base outside ACPI.Patch: {stray[:3]}')
    return new


def system_type_kit(base, name, holder='lane-a', kits=None, validator=None):
    kits, validator = kits or KITS, validator or OCVALIDATE
    if not re.fullmatch(r'[A-Za-z0-9][A-Za-z0-9._-]*', name):
        raise Refusal(f'kit name must be one plain directory name: {name!r}')
    out = pathlib.Path(kits) / name
    if out.exists():
        raise Refusal(f'{out} exists; give each kit a new name')
    source = base_config(base)
    base_bytes = source.read_bytes()
    config = system_type_config(base_bytes)
    model, fp = identity_of(config)
    tmp = pathlib.Path(kits) / f'.{name}.tmp'
    shutil.rmtree(tmp, ignore_errors=True)
    tmp.mkdir(parents=True, mode=0o700)
    try:
        write_secret(tmp / 'config.plist', plistlib.dumps(config))
        result = run_ocvalidate(validator, tmp / 'config.plist', tmp / 'ocvalidate.log')
        origin = source.resolve().relative_to(ROOT) if under(source, ROOT) else source
        meta = {'name': name, 'holder': holder, 'risk': 'attended',
                'description': f'#903 system-type 2 on {model} {fp}: one ACPI.Patch entry (FADT Preferred_PM_Profile '
                               f'8 -> 2), everything else as {origin} (sha256 '
                               f'{hashlib.sha256(base_bytes).hexdigest()[:16]})',
                'changed_key_paths': ['ACPI.Patch (one entry appended)'],
                'ocvalidate': result,
                'expect': ['ioreg -p IODeviceTree -n / -r -d1: "system-type" = <02>',
                           'defaults -currentHost read com.apple.systemsettings.extensions current_state: '
                           '"powersource.battery" = 1',
                           'pmset -g and pmset -g custom as ID1', 'no newly loaded Apple kext']}
        (tmp / 'kit.json').write_text(json.dumps(meta, indent=2) + '\n')
        tmp.rename(out)
    except BaseException:
        shutil.rmtree(tmp, ignore_errors=True)
        raise
    return out, meta


# ---------------------------------------------------------------- seed-state

def manifest_pmset(path=None):
    """(settings, readback) of the pmset component of the provisioning manifest provision.py would use."""
    paths = [pathlib.Path(path)] if path else [p for p in MANIFESTS if p.exists()][:1]
    if not paths or not paths[0].exists():
        raise Refusal('no provisioning manifest found')
    manifest = json.loads(paths[0].read_text())
    for component in manifest.get('components', []):
        if component.get('kind') == 'pmset':
            settings, readback = component.get('settings') or {}, component.get('readback') or {}
            for k, v in list(settings.items()) + list(readback.items()):
                if not re.fullmatch(r'[A-Za-z]+', k) or not re.fullmatch(r'[0-9]+', str(v)):
                    raise Refusal(f'{paths[0]}: pmset entry {k!r}={v!r} is not a plain key and number')
            if not settings or not readback:
                raise Refusal(f'{paths[0]}: the pmset component has no settings or readback')
            return settings, readback
    raise Refusal(f'{paths[0]} has no pmset component')


DAEMON_SCRIPT = r'''#!/bin/sh
# BigSurf identity one-shot (Platform ID3, tools/identity.py seed-state): at the first boot on the new hardware
# UUID, apply the provisioning manifest's pmset block and log the readback. The plist is removed once the readback
# matches. Nothing here locks the session or reboots.
# Early in the first boot of a new model powerd may not list every key yet (#901: standby and powernap were absent
# 24 s after boot): a missing key is read again every WAIT s, TRIES times. The manifest reads every key back, so a key
# still missing then counts as a difference and the plist stays for the next boot. A key listed with another value
# gets the block applied once more.
R=${BSID_TEST_ROOT:-}
B=${BSID_TEST_BIN:-}
IOREG=${B:-/usr/sbin}/ioreg PMSET=${B:-/usr/bin}/pmset SLEEP=${B:-/bin}/sleep
NEW=@NEW@
SETTINGS='@SETTINGS@'
READBACK='@READBACK@'
TRIES=12 WAIT=10
LOG="$R/Library/Logs/BigSurf/identity-pmset.log"
mkdir -p "${LOG%/*}"
exec >>"$LOG" 2>&1
echo "$(date -u +%Y-%m-%dT%H:%M:%SZ) identity-pmset"
booted=$($IOREG -rd1 -c IOPlatformExpertDevice | awk -F'"' '$2 == "IOPlatformUUID" {print $4}')
if [ "$booted" != "$NEW" ]; then echo "the booted hardware UUID is not the new identity's; nothing done"; exit 0; fi
n=0
until $PMSET -g >/dev/null 2>&1 || [ $n -ge 30 ]; do n=$((n + 1)); $SLEEP 2; done
armed=
[ -f "$R@HIBERNATE_STATE@" ] && armed=1
apply() {
	if [ -n "$armed" ]; then echo "hibernation armed (@HIBERNATE_STATE@); pmset left alone"; return; fi
	# shellcheck disable=SC2086
	$PMSET -a $SETTINGS; echo "pmset -a $SETTINGS: rc $?"
}
check() {   # missing, bad: the readback keys $got does not list, and the ones it lists with another value
	missing= bad=
	for kv in $READBACK; do
		r=$(echo "$got" | awk -v k="${kv%%=*}" -v v="${kv#*=}" \
			'$1 == k {seen = 1; if ($2 == v) ok = 1} END {print ok ? "ok" : seen ? "bad" : "missing"}')
		case $r in missing) missing="$missing ${kv%%=*}" ;; bad) bad="$bad ${kv%%=*}" ;; esac
	done
}
apply
t=0 again= said=
while :; do
	got=$($PMSET -g)
	check
	[ -z "$missing$bad" ] && break
	if [ -n "$bad" ] && [ -z "$again$armed" ]; then
		again=1; echo "readback differs:$bad; applying the block again"; apply; continue
	fi
	[ -n "$missing" ] && [ $t -lt $TRIES ] || break
	[ -n "$said" ] || echo "pmset -g lists no$missing yet; reading again every $WAIT s, at most $TRIES times"
	said=1 t=$((t + 1))
	$SLEEP $WAIT
done
[ -n "$bad" ] && echo "readback differs:$bad"
[ -n "$missing" ] && echo "readback missing:$missing (still not listed after $((t * WAIT)) s; the plist stays for the next boot)"
if [ -z "$missing$bad" ]; then echo "readback as manifest${said:+ after $((t * WAIT)) s}"; fi
echo "pmset -g:"; echo "$got"
echo "pmset -g custom:"; $PMSET -g custom
if [ -z "$missing$bad" ]; then rm -f "$R/Library/LaunchDaemons/@LABEL@.plist"; echo "done; @LABEL@.plist removed"; fi
exit 0
'''

SEED_SCRIPT = r'''#!/bin/sh
# BigSurf identity seed-state (Platform ID3, tools/identity.py seed-state), run as root through
# `surface.py root-script` before the identity kit is installed: copies the booted UUID's pmset plist and the owner's
# ByHost display and ColorSync plists to the new UUID's names and installs the one-shot LaunchDaemon @LABEL@.
# It prints no identity value. A host run sets BSID_TEST_ROOT (stands in for /) and BSID_TEST_BIN (doubles).
set -u
R=${BSID_TEST_ROOT:-}
B=${BSID_TEST_BIN:-}
IOREG=${B:-/usr/sbin}/ioreg PLUTIL=${B:-/usr/bin}/plutil LAUNCHCTL=${B:-/bin}/launchctl CHOWN=${B:-/usr/sbin}/chown
OLD=@OLD@
NEW=@NEW@
OWNER=@OWNER@
LABEL=@LABEL@
fail() { echo "seed-state: FAIL: $*"; exit 1; }
booted=$($IOREG -rd1 -c IOPlatformExpertDevice | awk -F'"' '$2 == "IOPlatformUUID" {print $4}')
[ -n "$booted" ] || fail "ioreg names no IOPlatformUUID"
[ "$booted" = "$OLD" ] || fail "the booted hardware UUID is not the one this script was made from; nothing written"
[ ! -f "$R@HIBERNATE_STATE@" ] || fail "hibernation is armed (@HIBERNATE_STATE@); surface.py hibernate disarm first"
[ -d "$R/Users/$OWNER" ] || fail "no home directory for $OWNER"
copy() {   # SRC DST WHAT: copy keeping owner and mode; an existing DST is kept
	if [ -e "$2" ]; then
		if cmp -s "$1" "$2"; then echo "$3: already copied"; else echo "$3: the new UUID's file exists; kept"; fi
		return 0
	fi
	cp -p "$1" "$2.seed-new" || fail "$3: copy failed"
	$PLUTIL -lint "$2.seed-new" >/dev/null || { rm -f "$2.seed-new"; fail "$3: the copy is not a valid plist"; }
	mv "$2.seed-new" "$2" || fail "$3: rename failed"
	echo "$3: copied"
}
PREFS="$R/Library/Preferences"
if [ -f "$PREFS/com.apple.PowerManagement.$OLD.plist" ]; then
	copy "$PREFS/com.apple.PowerManagement.$OLD.plist" "$PREFS/com.apple.PowerManagement.$NEW.plist" "pmset plist"
else
	echo "pmset plist: the booted UUID has none (the LaunchDaemon applies the manifest block)"
fi
BYHOST="$R/Users/$OWNER/Library/Preferences/ByHost"
found=0
for f in @BYHOST_GLOBS@; do
	[ -f "$f" ] || continue
	base=${f##*/}; domain=${base%.$OLD.plist}
	copy "$f" "$BYHOST/$domain.$NEW.plist" "ByHost $domain"
	found=$((found + 1))
done
echo "ByHost: $found display/ColorSync file(s) for the booted UUID"
SUPPORT="$R/Library/Application Support/BigSurf"
mkdir -p "$SUPPORT" "$R/Library/LaunchDaemons" || fail "mkdir failed"
cat > "$SUPPORT/identity-pmset.sh.seed-new" <<'BIGSURF_DAEMON_EOF'
@DAEMON@BIGSURF_DAEMON_EOF
chmod 755 "$SUPPORT/identity-pmset.sh.seed-new" && mv "$SUPPORT/identity-pmset.sh.seed-new" "$SUPPORT/identity-pmset.sh" \
	|| fail "daemon script not written"
cat > "$R/Library/LaunchDaemons/$LABEL.plist.seed-new" <<'BIGSURF_PLIST_EOF'
@PLIST@BIGSURF_PLIST_EOF
$PLUTIL -lint "$R/Library/LaunchDaemons/$LABEL.plist.seed-new" >/dev/null || fail "LaunchDaemon plist is not valid"
chmod 644 "$R/Library/LaunchDaemons/$LABEL.plist.seed-new" \
	&& mv "$R/Library/LaunchDaemons/$LABEL.plist.seed-new" "$R/Library/LaunchDaemons/$LABEL.plist" || fail "plist not written"
$CHOWN root:wheel "$SUPPORT/identity-pmset.sh" "$R/Library/LaunchDaemons/$LABEL.plist" || fail "chown failed"
# Loaded at the next boot; enable clears a disabled override so launchd does not skip it.
$LAUNCHCTL enable "system/$LABEL" || fail "launchctl enable failed"
echo "LaunchDaemon $LABEL: installed for the next boot"
echo "seed-state: ok"
'''


def seed_script(old_uuid, new_uuid, owner, settings, readback):
    """OLD_UUID and NEW_UUID are hardware UUIDs (hardware_uuid() of the identities' SystemUUIDs)."""
    for value in (old_uuid, new_uuid):
        if not UUID_RE.fullmatch(value):
            raise Refusal('a hardware UUID is not an upper-case UUID')
    if old_uuid == new_uuid:
        raise Refusal('the new identity has the booted UUID; nothing UUID-keyed moves')
    if not USER_RE.fullmatch(owner):
        raise Refusal(f'{owner!r} is not a plain user name')
    settings_text = ' '.join(f'{k} {v}' for k, v in settings.items())
    readback_text = ' '.join(f'{k}={v}' for k, v in readback.items())
    daemon = DAEMON_SCRIPT
    for key, value in {'@NEW@': new_uuid, '@SETTINGS@': settings_text, '@READBACK@': readback_text,
                       '@HIBERNATE_STATE@': HIBERNATE_STATE, '@LABEL@': PMSET_LABEL}.items():
        daemon = daemon.replace(key, value)
    plist = plistlib.dumps({'Label': PMSET_LABEL, 'RunAtLoad': True,
                            'ProgramArguments': ['/bin/sh', '/Library/Application Support/BigSurf/identity-pmset.sh']}
                           ).decode()
    globs = ' '.join(f'"$BYHOST"/{d}."$OLD".plist' for d in BYHOST_DOMAINS)
    script = SEED_SCRIPT
    for key, value in {'@OLD@': old_uuid, '@NEW@': new_uuid, '@OWNER@': owner, '@LABEL@': PMSET_LABEL,
                       '@HIBERNATE_STATE@': HIBERNATE_STATE, '@BYHOST_GLOBS@': globs,
                       '@DAEMON@': daemon, '@PLIST@': plist}.items():
        script = script.replace(key, value)
    return script


DOUBLES = {
    'ioreg': '#!/bin/sh\nprintf \'+-o Root\\n  {\\n    "IOPlatformUUID" = "%s"\\n  }\\n\' "$BSID_DOUBLE_UUID"\n',
    'plutil': '#!/bin/sh\n[ "$1" = -lint ] && [ -f "$2" ] && grep -q "<plist" "$2" && echo "$2: OK"\n',
    'launchctl': '#!/bin/sh\necho "launchctl $*" >> "$BSID_TEST_ROOT/.calls"\n',
    'chown': '#!/bin/sh\necho "chown $*" >> "$BSID_TEST_ROOT/.calls"\n',
    'sleep': '#!/bin/sh\nexit 0\n',
    # pmset -a K V ... is remembered in $BSID_TEST_ROOT/.pmset; -g prints it as pmset does ("SleepDisabled" for
    # disablesleep); -g custom prints the AC block.
    'pmset': '''#!/bin/sh
S="$BSID_TEST_ROOT/.pmset"
touch "$S"
echo "pmset $*" >> "$BSID_TEST_ROOT/.calls"
case "$1" in
-a) shift; while [ $# -ge 2 ]; do k=$1; [ "$k" = disablesleep ] && k=SleepDisabled
	grep -v "^$k " "$S" > "$S.new"; echo "$k $2" >> "$S.new"; mv "$S.new" "$S"; shift 2; done ;;
-g) if [ "${2:-}" = custom ]; then echo "AC Power:"; sed 's/^/ /' "$S"
	else echo "System-wide power settings:"; echo "Currently in use:"; sed 's/^/ /' "$S"; fi ;;
esac
''',
}


def write_doubles(bindir):
    bindir = pathlib.Path(bindir)
    bindir.mkdir(parents=True, exist_ok=True)
    for name, text in DOUBLES.items():
        (bindir / name).write_text(text)
        os.chmod(bindir / name, 0o755)
    return bindir


def host_run(script_path, old_uuid, owner, new_uuid):
    """Run SCRIPT_PATH under /bin/sh against doubles in a scratch root with the booted UUID's files, then the
    daemon script on the new UUID; returns the log (which holds no identity value)."""
    with tempfile.TemporaryDirectory(prefix='identity-seed-') as tmp:
        root, bindir = pathlib.Path(tmp) / 'root', write_doubles(pathlib.Path(tmp) / 'bin')
        prefs = root / 'Library/Preferences'
        byhost = root / 'Users' / owner / 'Library/Preferences/ByHost'
        byhost.mkdir(parents=True)
        prefs.mkdir(parents=True)
        plist = plistlib.dumps({'double': True})
        (prefs / f'com.apple.PowerManagement.{old_uuid}.plist').write_bytes(plist)
        for domain in ('com.apple.windowserver.displays', 'com.apple.ColorSync.Devices', 'com.apple.Spotlight'):
            (byhost / f'{domain}.{old_uuid}.plist').write_bytes(plist)
        env = dict(os.environ, BSID_TEST_ROOT=str(root), BSID_TEST_BIN=str(bindir), BSID_DOUBLE_UUID=old_uuid)
        seed = subprocess.run(['/bin/sh', str(script_path)], env=env, capture_output=True, text=True, timeout=60)
        env['BSID_DOUBLE_UUID'] = new_uuid
        daemon = root / 'Library/Application Support/BigSurf/identity-pmset.sh'
        boot = subprocess.run(['/bin/sh', str(daemon)], env=env, capture_output=True, text=True, timeout=60) \
            if daemon.exists() else None
        log_file = root / 'Library/Logs/BigSurf/identity-pmset.log'
        log = (f'host run of {script_path.name} against doubles (tools/identity.py DOUBLES)\n'
               f'seed rc {seed.returncode}\n{seed.stdout}{seed.stderr}'
               f'daemon on the new UUID rc {boot.returncode if boot else "not installed"}\n'
               f'{log_file.read_text() if log_file.exists() else ""}'
               f'LaunchDaemon plist left: {(root / "Library/LaunchDaemons" / f"{PMSET_LABEL}.plist").exists()}\n')
    for value in (old_uuid, new_uuid):
        log = log.replace(value, '<uuid>')
    ok = seed.returncode == 0 and boot is not None and boot.returncode == 0 and 'readback as manifest' in log
    return ok, log


def seed_state(identity_path, out, old_path=None, owner=None, manifest=None, identity_dir=None):
    old_path, identity_dir = old_path or SMBIOS, identity_dir or IDENTITY_DIR
    out = pathlib.Path(out)
    if not under(out, identity_dir):
        raise Refusal(f'{out} is not under {identity_dir}; the script names both hardware UUIDs')
    if out.exists():
        raise Refusal(f'{out} exists; give each script a new name')
    new, old = load_identity(identity_path), load_identity(old_path)
    if owner is None:
        try:
            owner = json.loads(ACCESS.read_text()).get('user')
        except (OSError, ValueError):
            owner = None
        if not owner:
            raise Refusal(f'--user is needed ({ACCESS} names no user)')
    settings, readback = manifest_pmset(manifest)
    old_uuid, new_uuid = hardware_uuid(old['SystemUUID']), hardware_uuid(new['SystemUUID'])
    script = seed_script(old_uuid, new_uuid, owner, settings, readback)
    write_secret(out, script.encode())
    return out, old_uuid, new_uuid, owner


# ---------------------------------------------------------------- baseline (ID1 reading list)

def field_reduce():
    spec = importlib.util.spec_from_file_location('identity_field_reduce', TOOLS / 'field_reduce.py')
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def parse_pmset(text):
    """`pmset -g` / `pmset -g custom` as {section: {key: value}} (tools/surface.py parse_pmset)."""
    line_re = re.compile(r'^\s+(\S.*?)\s+(\S+)(?:\s+\(.*\))?\s*$')
    sections, current = {}, None
    for line in (text or '').splitlines():
        if line.strip() and not line[0].isspace() and line.rstrip().endswith(':'):
            current = sections.setdefault(line.strip()[:-1], {})
        elif current is not None and (match := line_re.match(line)):
            current[match.group(1)] = match.group(2)
    return sections


def _text(v):
    if isinstance(v, (bytes, bytearray)):
        s = bytes(v).rstrip(b'\0')
        try:
            return s.decode('ascii') if all(32 <= c < 127 for c in s) else s.hex()
        except UnicodeDecodeError:
            return s.hex()
    return v


def first_node(plist_bytes):
    try:
        nodes = plistlib.loads(plist_bytes) if plist_bytes else []
    except Exception:
        return None
    if isinstance(nodes, dict):
        nodes = [nodes]
    return nodes[0] if nodes else None


def kext_ids(text):
    return sorted(set(re.findall(r'\s([A-Za-z0-9][\w.\-]*\.[\w.\-]+) \([^)]*\) [0-9A-Fa-f-]{36}', text or '')))


def facts_from(raw, salt):
    """The comparable readings of one collection; RAW is {name: text or bytes} as read, SALT tokens names and MACs.
    Nothing returned holds an identity value."""
    fr = field_reduce()
    platform = first_node(raw.get('platform')) or {}
    board = _text(platform.get('board-id'))
    systype = platform.get('system-type')
    serial, huuid = platform.get('IOPlatformSerialNumber'), platform.get('IOPlatformUUID')
    facts = {'hw_model': (raw.get('hw.model') or '').strip() or None, 'board_id': board,
             'platform_model': _text(platform.get('model')),
             'system_type': systype[0] if isinstance(systype, bytes) and systype else systype,
             'platform_fingerprint': platform_fingerprint(serial, huuid) if serial and huuid else None}
    x86 = first_node(raw.get('x86')) or {}
    facts['x86_resource'] = (x86.get('IOPPFDiagDict') or {}).get('ResourceName')
    fbs = raw.get('framebuffer')
    try:
        nodes = plistlib.loads(fbs) if fbs else []
    except Exception:
        nodes = []
    nodes = [nodes] if isinstance(nodes, dict) else nodes
    facts['agpm_on_framebuffer'] = any(c.get('IOObjectClass') == 'AGPM'
                                       for n in nodes for c in n.get('IORegistryEntryChildren', []))
    facts['report_keys'] = sorted({k for n in nodes for k in n if k.startswith('BigSurf')})
    agdp = first_node(raw.get('agdp'))
    facts['agdp_config'] = None if agdp is None else (agdp.get('ConfigMap') or {}).get(board, 'Default')
    facts['pmset'] = parse_pmset(raw.get('pmset -g'))
    facts['pmset_custom'] = parse_pmset(raw.get('pmset -g custom'))
    facts['internal_battery'] = 'InternalBattery-0' in (raw.get('pmset -g batt') or '')
    facts['pm_plist_booted_uuid'] = raw.get('pm-plist-uuid') == 'yes'
    m = re.search(r'"?powersource\.battery"?\s*=\s*(\d+)', raw.get('current_state') or '')
    facts['powersource_battery'] = int(m.group(1)) if m else None
    facts['kexts'] = kext_ids(raw.get('kexts'))
    try:
        displays = json.loads(raw.get('displays') or '{}').get('SPDisplaysDataType', [])
    except ValueError:
        displays = []
    facts['displays'] = sorted(f"{d.get('_name')} {d.get('_spdisplays_resolution') or d.get('_spdisplays_pixels')}"
                               for g in displays for d in g.get('spdisplays_ndrvs', []))
    ports, port = [], {}
    for line in (raw.get('ports') or '').splitlines():
        if line.startswith('Hardware Port:'):
            port = {'port': line.split(':', 1)[1].strip()}
            ports.append(port)
        elif line.startswith('Device:'):
            port['device'] = line.split(':', 1)[1].strip()
        elif line.startswith('Ethernet Address:'):
            port['mac'] = fr.token(line.split(':', 1)[1].strip().lower(), salt, 'mac')
    facts['ports'] = ports
    for key in ('ComputerName', 'LocalHostName'):
        value = (raw.get(key) or '').strip()
        facts[key] = fr.token(value, salt, 'name') if value else None
    facts['filevault'] = (raw.get('fdesetup') or '').strip()
    hib = raw.get('hibernate') or ''
    facts['hibernate_armed'] = None if 'armed:' not in hib else not re.search(r'^armed: no$', hib, re.M)
    facts['fallback_models'] = re.findall(r'^(?:EFI/OC|fallback \d+):.*?model (\S+)', raw.get('fallbacks') or '', re.M)
    try:
        support = plistlib.loads(raw['platform-support']) if raw.get('platform-support') else {}
    except Exception:
        support = {}
    facts['platform_support'] = {m: BOARD_IDS[m] in support.get('SupportedBoardIds', [])
                                 or m in support.get('SupportedModelProperties', []) for m in BOARD_IDS}
    facts['applegva'] = json.loads(raw.get('applegva') or '{}')
    procs = set((raw.get('ps') or '').split())
    facts['processes'] = {p: any(x.endswith('/' + p) or x == p for x in procs)
                          for p in ('TouchBarServer', 'biometrickitd')}
    facts['reports'] = sorted(HOME_RE.sub('~', r) for r in (raw.get('reports') or '').splitlines() if r)
    facts['bigsurf_status_rc'] = raw.get('bigsurf-status-rc')
    return facts


HOME_RE = re.compile(r'/Users/(?!Shared/)[^/\s"\']+')

READINGS = [   # name, command (argv), whether the command needs the owner's GUI user (all run as the ssh user)
    ('hw.model', ['/usr/sbin/sysctl', '-n', 'hw.model']),
    ('platform', ['/usr/sbin/ioreg', '-a', '-rd1', '-c', 'IOPlatformExpertDevice']),
    ('pmset -g', ['/usr/bin/pmset', '-g']),
    ('pmset -g custom', ['/usr/bin/pmset', '-g', 'custom']),
    ('pmset -g therm', ['/usr/bin/pmset', '-g', 'therm']),
    ('pmset -g batt', ['/usr/bin/pmset', '-g', 'batt']),
    ('current_state', ['/usr/bin/defaults', '-currentHost', 'read', 'com.apple.systemsettings.extensions',
                       'current_state']),
    ('kexts', ['/usr/bin/kmutil', 'showloaded', '--list-only']),
    ('x86', ['/usr/sbin/ioreg', '-a', '-r', '-d1', '-c', 'X86PlatformPlugin']),
    ('framebuffer', ['/usr/sbin/ioreg', '-a', '-r', '-d2', '-c', 'BigSurfIntelFramebuffer']),
    ('agdp', ['/usr/sbin/ioreg', '-a', '-r', '-d1', '-c', 'AppleGraphicsDevicePolicy']),
    ('displays', ['/usr/sbin/system_profiler', 'SPDisplaysDataType', '-json']),
    ('ports', ['/usr/sbin/networksetup', '-listallhardwareports']),
    ('ComputerName', ['/usr/sbin/scutil', '--get', 'ComputerName']),
    ('LocalHostName', ['/usr/sbin/scutil', '--get', 'LocalHostName']),
    ('fdesetup', ['/usr/bin/fdesetup', 'status']),
    ('hibernate', [sys.executable, '-I', str(TOOLS / 'surface.py'), 'hibernate', 'status']),
    ('fallbacks', [sys.executable, '-I', str(TOOLS / 'surface.py'), 'fallbacks']),
    ('bigsurf-status', [sys.executable, '-I', str(TOOLS / 'bigsurf.py'), 'status']),
    ('ps', ['/bin/ps', '-axo', 'comm']),
]
PLATFORM_SUPPORT = '/System/Library/CoreServices/PlatformSupport.plist'
APPLEGVA = '/System/Library/PrivateFrameworks/AppleGVA.framework'
REPORT_DIRS = ('/Library/Logs/DiagnosticReports', '~/Library/Logs/DiagnosticReports')


def scrub(text, secret_values, salt):
    """TEXT with every identity value replaced, home paths as ~ and MAC addresses as salted tokens
    (tools/field_reduce.py redact)."""
    for value, label in secret_values:
        if value:
            text = text.replace(value, label)
    return field_reduce().redact({'text': text}, salt)['text']


def baseline_salt(path=None):
    """A per-device salt kept in private/identity, so tokens agree between the ID1 and ID3 collections and cannot be
    reversed off the device."""
    path = pathlib.Path(path or IDENTITY_DIR / 'baseline-salt')
    if not path.exists():
        write_secret(path, secrets.token_hex(16).encode())
    return path.read_text().strip()


def collect(run_command=None, read_file=None, salt=None):
    """{name: text or bytes} of the reading list, read-only."""
    def default_run(argv):
        try:
            r = subprocess.run(argv, capture_output=True, timeout=300)
            return r.returncode, r.stdout
        except (OSError, subprocess.TimeoutExpired) as error:
            return -1, str(error).encode()
    run_command = run_command or default_run
    read_file = read_file or (lambda p: pathlib.Path(p).read_bytes() if pathlib.Path(p).exists() else None)
    raw, rcs = {}, {}
    for name, argv in READINGS:
        rc, out = run_command(argv)
        rcs[name] = rc
        binary = name in ('platform', 'x86', 'framebuffer', 'agdp')
        raw[name] = out if binary else out.decode(errors='replace')
    raw['bigsurf-status-rc'] = rcs.get('bigsurf-status')
    platform = first_node(raw.get('platform')) or {}
    huuid = str(platform.get('IOPlatformUUID') or '')
    raw['pm-plist-uuid'] = 'yes' if huuid and read_file(
        f'/Library/Preferences/com.apple.PowerManagement.{huuid}.plist') is not None else 'no'
    raw['platform-support'] = read_file(PLATFORM_SUPPORT)
    gva = {}
    rc, listing = run_command(['/usr/bin/find', APPLEGVA, '-name', '*.plist'])
    for path in (listing.decode(errors='replace').split('\n') if rc == 0 else []):
        data = read_file(path) if path else None
        for model, board in BOARD_IDS.items():
            if data and (board.encode() in data or model.encode() in data):
                gva.setdefault(model, []).append(path.replace(APPLEGVA + '/', ''))
    raw['applegva'] = json.dumps(gva)
    names = []
    for d in REPORT_DIRS:
        rc, out = run_command(['/bin/ls', os.path.expanduser(d)])
        names += [f'{d}/{n}' for n in out.decode(errors='replace').split('\n')
                  if rc == 0 and re.search(r'\.(panic|ips|crash)$', n)]
    raw['reports'] = '\n'.join(names)
    return raw, rcs


def baseline(out, run_command=None, read_file=None, salt=None, now=None):
    out = pathlib.Path(out)
    out.mkdir(parents=True, exist_ok=True)
    target = out / 'baseline.json'
    if target.exists():
        raise Refusal(f'{target} exists; each collection goes into its own run directory')
    salt = salt or baseline_salt()
    raw, rcs = collect(run_command, read_file)
    platform = first_node(raw.get('platform')) or {}
    secret_values = [(str(platform.get('IOPlatformSerialNumber') or ''), '<serial>'),
                     (str(platform.get('IOPlatformUUID') or ''), '<hardware-uuid>')]
    readings = {}
    for name, value in raw.items():
        # The registry nodes and the host names go in only as facts (identity keys dropped, names as tokens).
        if name in ('platform', 'x86', 'framebuffer', 'agdp', 'platform-support', 'ComputerName', 'LocalHostName') \
                or not isinstance(value, str):
            continue
        readings[name] = {'rc': rcs.get(name), 'text': scrub(value, secret_values, salt)}
    facts = facts_from(raw, salt)
    doc = {'collected': (now or datetime.datetime.now(datetime.timezone.utc)).isoformat(timespec='seconds'),
           'tool': 'tools/identity.py baseline', 'facts': facts, 'readings': readings}
    text = json.dumps(doc, indent=1, sort_keys=True) + '\n'
    for value, _ in secret_values:
        if value and value in text:
            raise Refusal('an identity value survived the redaction; nothing written')
    target.write_text(text)
    return target, facts


# ---------------------------------------------------------------- compare

EQUAL = ('system_type', 'pmset', 'pmset_custom', 'internal_battery', 'pm_plist_booted_uuid', 'report_keys',
         'displays', 'ports', 'ComputerName', 'LocalHostName', 'filevault', 'bigsurf_status_rc')
# What a switch to the model changes beyond the identity keys, from the #901 Platform ID3 readings on the Surface.
MODEL_CHANGES = {
    'MacBookPro16,2': {
        # AppleGraphicsPowerManagement's Info.plist has an entry for the board, so AGPM stays on the framebuffer.
        'agpm_on_framebuffer': True,
        # A laptop model: powerd lists Low Power Mode in pmset -g and in each pmset -g custom block.
        'pmset_keys': ('lowpowermode',),
        # Apple kexts the board loads, none with an attached instance on the Surface: the legacy platform plugins
        # (X86PlatformPlugin stays the attached one), the Ice Lake FIVR driver, and the USB audio and serial
        # drivers (no USB audio or serial device; the only serial instance is SurfaceSerialHubDriver).
        'kexts': ('com.apple.driver.ACPI_SMC_PlatformPlugin', 'com.apple.driver.IOPlatformPluginLegacy',
                  'com.apple.driver.AppleFIVRDriver', 'com.apple.driver.AppleUSBAudio', 'com.apple.iokit.IOAudioFamily',
                  'com.apple.driver.usb.cdc.acm', 'com.apple.driver.usb.serial'),
    },
    'iMac20,1': {'agpm_on_framebuffer': True},
}
# Kexts that load with something other than the model; a new one is listed under other, with the reason.
INCIDENTAL_KEXTS = {'com.apple.driver.DiskImages.CryptoEncoding': 'loads with a mounted system cryptex'}
INFO = ('powersource_battery', 'processes', 'hibernate_armed', 'fallback_models', 'platform_support', 'applegva',
        'platform_model')


def flat(d, prefix=''):
    out = {}
    for k, v in (d or {}).items():
        if isinstance(v, dict):
            out.update(flat(v, f'{prefix}{k}/'))
        else:
            out[f'{prefix}{k}'] = v
    return out


def compare(before, after, model=TARGET_MODEL, identity_fp=None):
    """(expected, unexpected, other) lines between two fact dicts."""
    expected, unexpected, other = [], [], []
    board, changes = BOARD_IDS[model], MODEL_CHANGES.get(model, {})
    want = {'hw_model': model, 'board_id': board, 'x86_resource': f'{board}.plist', 'agdp_config': 'Default'}
    if 'agpm_on_framebuffer' in changes:
        want['agpm_on_framebuffer'] = changes['agpm_on_framebuffer']
    elif before.get('agpm_on_framebuffer') != after.get('agpm_on_framebuffer'):
        other.append(f"agpm_on_framebuffer: {before.get('agpm_on_framebuffer')} -> {after.get('agpm_on_framebuffer')}")
    for key, value in want.items():
        line = f'{key}: {before.get(key)} -> {after.get(key)}'
        if after.get(key) == value:
            expected.append(line)
        else:
            unexpected.append(f'{line} (want {value})')
    fp_before, fp_after = before.get('platform_fingerprint'), after.get('platform_fingerprint')
    if identity_fp is not None:
        (expected if fp_after == identity_fp else unexpected).append(
            f'platform fingerprint {fp_before} -> {fp_after}' +
            ('' if fp_after == identity_fp else f' (want the identity file\'s {identity_fp})'))
    else:
        (expected if fp_after != fp_before else unexpected).append(
            f'platform fingerprint {fp_before} -> {fp_after}' + ('' if fp_after != fp_before else ' (unchanged)'))
    for key in EQUAL:
        a, b = before.get(key), after.get(key)
        if a == b:
            continue
        if isinstance(a, dict) or isinstance(b, dict):
            fa, fb = flat(a), flat(b)
            for k in sorted(set(fa) | set(fb)):
                if fa.get(k) == fb.get(k):
                    continue
                line = f'{key} {k}: {fa.get(k)} -> {fb.get(k)}'
                if key in ('pmset', 'pmset_custom') and fa.get(k) is None \
                        and k.rsplit('/', 1)[-1] in changes.get('pmset_keys', ()):
                    expected.append(f'{line} ({model} lists it)')
                else:
                    unexpected.append(line)
        else:
            unexpected.append(f'{key}: {a} -> {b}')
    old, new = set(before.get('kexts') or []), set(after.get('kexts') or [])
    for k in sorted(new - old):
        if k in changes.get('kexts', ()):
            expected.append(f'kext newly loaded: {k} ({model} board kext)')
        elif k in INCIDENTAL_KEXTS:
            other.append(f'kext newly loaded: {k} ({INCIDENTAL_KEXTS[k]})')
        else:
            unexpected.append(f'kext newly loaded: {k}')
    for k in sorted(old - new):
        other.append(f'kext no longer loaded: {k}')
    for r in sorted(set(after.get('reports') or []) - set(before.get('reports') or [])):
        unexpected.append(f'new diagnostic report: {r}')
    for key in INFO:
        if before.get(key) != after.get(key):
            other.append(f'{key}: {before.get(key)} -> {after.get(key)}')
    return expected, unexpected, other


def load_facts(run_dir):
    return json.loads((pathlib.Path(run_dir) / 'baseline.json').read_text())['facts']


# ---------------------------------------------------------------- CLI

def main(argv=None):
    parser = argparse.ArgumentParser(prog='identity.py', description=__doc__.split('\n\n')[0],
                                     formatter_class=argparse.RawDescriptionHelpFormatter, epilog=__doc__.split('\n\n', 2)[2])
    sub = parser.add_subparsers(dest='command', required=True)
    p = sub.add_parser('mint')
    p.add_argument('--model', required=True)
    p.add_argument('--out', required=True)
    p.add_argument('--rom-from')
    p.add_argument('--num', type=int, default=8)
    p.add_argument('--macserial')
    p = sub.add_parser('kit')
    p.add_argument('--base', required=True)
    p.add_argument('--identity', required=True)
    p.add_argument('--name', required=True)
    p.add_argument('--holder', default='lane-a')
    p.add_argument('--ocvalidate')
    p = sub.add_parser('system-type')
    p.add_argument('--base', required=True)
    p.add_argument('--name', required=True)
    p.add_argument('--holder', default='lane-a')
    p.add_argument('--ocvalidate')
    p = sub.add_parser('seed-state')
    p.add_argument('--identity', required=True)
    p.add_argument('--out', required=True)
    p.add_argument('--old')
    p.add_argument('--user')
    p.add_argument('--manifest')
    p.add_argument('--receipt', action='store_true')
    p = sub.add_parser('baseline')
    p.add_argument('--out', required=True)
    p = sub.add_parser('compare')
    p.add_argument('before')
    p.add_argument('after')
    p.add_argument('--identity')
    p.add_argument('--model', default=TARGET_MODEL)
    p = sub.add_parser('fingerprint')
    p.add_argument('files', nargs='+')
    args = parser.parse_args(argv)
    try:
        if args.command == 'mint':
            model, fp = mint(args.model, args.out, args.rom_from, args.macserial, args.num)
            print(f'minted {model} {fp} -> {args.out} (mode 0600)')
            print(f'owner: check the serial on Apple\'s coverage page by hand '
                  f'(plutil -extract SystemSerialNumber raw {shlex.quote(args.out)}); it must not resolve to a real Mac')
        elif args.command == 'kit':
            out, meta = kit(args.base, args.identity, args.name, args.holder, validator=args.ocvalidate)
            change = meta['identity_change']
            print(f"kit {out}: {change['from']['model']} {change['from']['fingerprint']} -> "
                  f"{change['to']['model']} {change['to']['fingerprint']}; ocvalidate {meta['ocvalidate']}")
            print(f'install: python3 -I tools/surface.py install {out} --identity-change')
        elif args.command == 'system-type':
            out, meta = system_type_kit(args.base, args.name, args.holder, validator=args.ocvalidate)
            print(f"kit {out}: {meta['description']}; ocvalidate {meta['ocvalidate']}")
            print(f'install: python3 -I tools/surface.py install {out}')
        elif args.command == 'seed-state':
            out, old_uuid, new_uuid, owner = seed_state(args.identity, args.out, args.old, args.user, args.manifest)
            print(f'seed script {out} (mode 0600) for user {owner}')
            if args.receipt:
                ok, log = host_run(out, old_uuid, owner, new_uuid)
                log_path = out.with_suffix('.host-run.log')
                log_path.write_text(log)
                print(log, end='')
                if not ok:
                    raise Refusal(f'the host run against doubles failed; no receipt (log {log_path})')
                # helper-receipt wants a host run against recorded Surface output (tools/surface_doubles.py); this
                # run's doubles (DOUBLES: a pmset that remembers what it was set to) are written here, so it refuses.
                if subprocess.run([sys.executable, '-I', str(TOOLS / 'surface.py'), 'helper-receipt', str(out),
                                   '--host-run-log', str(log_path)]).returncode:
                    raise Refusal(f'the host run passed (log {log_path}) and helper-receipt refused it; '
                                  f'the script has no receipt')
            print(f'run: python3 -I tools/surface.py root-script {out}')
        elif args.command == 'baseline':
            target, facts = baseline(args.out)
            print(f'{target}: hw.model {facts["hw_model"]}, board-id {facts["board_id"]}, '
                  f'{len(facts["kexts"])} kexts, platform fingerprint {facts["platform_fingerprint"]}')
        elif args.command == 'compare':
            fp = None
            if args.identity:
                ident = load_identity(args.identity)
                fp = identity_platform_fingerprint(ident)
            expected, unexpected, other = compare(load_facts(args.before), load_facts(args.after), args.model, fp)
            for title, lines in (('expected', expected), ('UNEXPECTED', unexpected), ('other', other)):
                print(f'{title}: {len(lines)}')
                for line in lines:
                    print(f'  {line}')
            return 1 if unexpected else 0
        elif args.command == 'fingerprint':
            for f in args.files:
                data = plistlib.loads(pathlib.Path(f).read_bytes())
                generic = data if 'SystemSerialNumber' in data else generic_of(data)
                platform = identity_platform_fingerprint(generic) if generic.get('SystemUUID') else None
                print(f'{f}: {generic.get("SystemProductName")} {fingerprint(generic)}, platform {platform}')
    except Refusal as error:
        print(f'identity.py {args.command}: refused: {error}', file=sys.stderr)
        return 2
    return 0


if __name__ == '__main__':
    sys.exit(main())
