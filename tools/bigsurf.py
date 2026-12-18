#!/usr/bin/env python3
"""BigSurf's entry point on a clone of this repository. Run with python3 -I.

  bootstrap   once, on the Surface itself: writes private/surface-access.json (mode 0600; asks the sudo
              password), checks the loopback ssh the tools use, installs the root helper, pulls the booted
              ESP as the base kit (private/baseline) and extracts the machine identity into
              private/smbios.plist. A rerun keeps what is there and checks it.
  doctor      what this machine has and what it lacks; writes nothing.
  fetch       places the pinned inputs (config/inputs.lock) of the components, or of the ids given, from
              --cache directories or their URLs; every file must match its sha256. Unpacks source archives
              and the KDK where the builds read them.
  build ID    builds one component of config/components.json into build/<id>-<commit8>-<builder>.
  install ID --lease-holder H
              installs that build: an esp-kext goes onto the running ESP (pulled fresh) through tools/prepare-kit.py
              and tools/surface.py install, then exit 3 "owner: reboot"; provision kinds go through
              tools/provision.py with private/platform/provision-manifest.local.json, generated from
              config/provision-manifest.template.json with this build and the builds earlier provision installs
              recorded; its lease step names H and it has no release step (H keeps the lease).
  status      after the reboot: the loaded UUID of each kext bigsurf.py installed, against its kit.
  prune-local [--apply] [--keep N]
              lists the build/ directories older than the newest N (default 3) of their component, except those an
              installed-kit or fallback record, a kit manifest, a helper receipt, a recent commit or a tool names
              (tools/prune-build.py holds the rules); --apply deletes them. private/ is never pruned: its largest
              directories are listed with their sizes.

On the Surface the tools reach the machine they run on through ssh to localhost, so every path they verify over
the network runs unchanged. A reboot is never issued on the device: the tools record it and exit 3 with
"owner: reboot" (docs/on-device.md).
"""
import argparse
import datetime
import getpass
import hashlib
import importlib.util
import json
import os
import pathlib
import plistlib
import re
import shlex
import shutil
import stat
import subprocess
import sys
import tarfile
import tempfile
import zipfile

ROOT = pathlib.Path(__file__).resolve().parent.parent
TOOLS = ROOT / 'tools'
GPT_HD = re.compile(r'HD\(\d+,GPT,([0-9A-Fa-f]{8}-(?:[0-9A-Fa-f]{4}-){3}[0-9A-Fa-f]{12})')
# What build-efi.py takes from private/smbios.plist into PlatformInfo.Generic.
IDENTITY_KEYS = ('SystemProductName', 'SystemSerialNumber', 'MLB', 'SystemUUID', 'ROM')
LOOPBACK_HOST = 'localhost'
OWNER_REBOOT = 3


def load_surface():
    spec = importlib.util.spec_from_file_location('bigsurf_surface', TOOLS / 'surface.py')
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def load_toolchain():
    spec = importlib.util.spec_from_file_location('bigsurf_toolchain', TOOLS / 'toolchain.py')
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


class Failure(Exception):
    pass


def run(argv, data=None, timeout=60):
    try:
        r = subprocess.run([str(a) for a in argv], input=data, capture_output=True, timeout=timeout)
    except (OSError, subprocess.TimeoutExpired) as e:
        return 127, b'', str(e).encode()
    return r.returncode, r.stdout, r.stderr


class Device:
    """The machine this checkout runs on, through the few commands bootstrap and doctor need. The host tests
    replace it with a double."""

    def user(self):
        return getpass.getuser()

    def home(self):
        return pathlib.Path.home()

    def nvram(self, name):
        rc, out, _ = run(['/usr/sbin/nvram', name])
        return out.decode(errors='replace') if rc == 0 else None

    def boot_session(self):
        rc, out, _ = run(['/usr/sbin/sysctl', '-n', 'kern.bootsessionuuid'])
        return out.decode().strip() if rc == 0 else None

    def loopback_session(self, user):
        """kern.bootsessionuuid read over ssh to localhost the way the tools connect (BatchMode), or None. The
        first connection records localhost's host key."""
        rc, out, _ = run(['/usr/bin/ssh', '-o', 'BatchMode=yes', '-o', 'ConnectTimeout=10',
                          '-o', 'StrictHostKeyChecking=accept-new', f'{user}@{LOOPBACK_HOST}',
                          'sysctl -n kern.bootsessionuuid'], timeout=30)
        return out.decode().strip() if rc == 0 else None

    def ssh_keygen(self, path):
        rc, _, err = run(['/usr/bin/ssh-keygen', '-q', '-t', 'ed25519', '-N', '', '-C', 'bigsurf-loopback',
                          '-f', path])
        if rc:
            raise Failure(f'ssh-keygen failed: {err.decode(errors="replace").strip()}')

    def sudo_ok(self, password):
        rc, _, _ = run(['/usr/bin/sudo', '-S', '-k', '-p', '', '/usr/bin/true'], data=(password + '\n').encode())
        return rc == 0

    def ask_password(self, user):
        return getpass.getpass(f'sudo password of {user} (kept in private/surface-access.json, mode 0600): ')

    def install_helper(self, surface):
        surface.install_helper()

    def pull_esp(self, surface, dest):
        return surface.pull_esp(dest)

    def path_exists(self, path):
        return pathlib.Path(path).exists()

    def toolchain_run(self, argv, **kwargs):
        return subprocess.check_output(argv, **kwargs)

    def command(self, argv):
        rc, out, err = run(argv)
        return (out or err).decode(errors='replace').strip() if rc == 0 else None


def say(state, what, detail=''):
    print(f'{state:8} {what}' + (f': {detail}' if detail else ''))


def read_access(path):
    return json.loads(path.read_text()) if path.exists() else None


def write_private(path, data):
    """Writes DATA (bytes) to PATH with mode 0600, through a temporary file renamed into place."""
    path.parent.mkdir(parents=True, exist_ok=True)
    tmp = path.with_name(path.name + '.tmp')
    fd = os.open(tmp, os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600)
    with os.fdopen(fd, 'wb') as stream:
        stream.write(data)
    os.chmod(tmp, 0o600)
    tmp.replace(path)


def booted_esp(device, surface):
    """(disk key, partition GUID) of the ESP OpenCore booted from, from its boot-path variable."""
    line = device.nvram(surface.BOOT_PATH_VAR)
    if not line:
        raise Failure('no OpenCore boot-path in NVRAM: this machine was not booted through OpenCore, and bootstrap '
                      'runs only on the Surface itself')
    value = line.rstrip('\n').split('\t', 1)[-1].replace('%00', '')
    match = GPT_HD.search(value)
    if not match:
        raise Failure(f'boot-path names no GPT partition: {value}')
    disk = 'internal_disk' if value.upper().startswith(surface.INTERNAL_NVME.upper()) else 'external_disk'
    return disk, match.group(1).upper()


def ensure_loopback(device, user):
    """Checks that ssh to localhost reaches this boot; authorizes this user's key for it when it does not."""
    local = device.boot_session()
    seen = device.loopback_session(user)
    if seen and seen == local:
        return 'ssh to localhost reaches this boot'
    ssh_dir = device.home() / '.ssh'
    ssh_dir.mkdir(mode=0o700, exist_ok=True)
    key = ssh_dir / 'id_ed25519'
    made = ''
    if not key.exists():
        device.ssh_keygen(key)
        made = f'made {key.name}; '
    public = (ssh_dir / 'id_ed25519.pub').read_text().strip()
    authorized = ssh_dir / 'authorized_keys'
    lines = authorized.read_text().splitlines() if authorized.exists() else []
    if public not in (line.strip() for line in lines):
        with authorized.open('a') as stream:
            stream.write(('\n' if lines and lines[-1] else '') + public + '\n')
        os.chmod(authorized, 0o600)
        made += f'authorized {key.name}.pub for localhost; '
    seen = device.loopback_session(user)
    if not seen:
        raise Failure(made + 'ssh to localhost still fails: turn on Remote Login (System Settings > General > '
                      'Sharing) and check that ~/.ssh/id_ed25519 has no passphrase')
    if seen != local:
        raise Failure(f'ssh to localhost reaches boot {seen}, not this one ({local})')
    return made + 'ssh to localhost reaches this boot'


def sudo_password(device, user, old):
    if old and old.get('sudo_password') and device.sudo_ok(old['sudo_password']):
        return old['sudo_password'], 'the recorded sudo password works'
    for _ in range(3):
        password = device.ask_password(user)
        if password and device.sudo_ok(password):
            return password, 'sudo accepted the password'
        print('sudo refused that password', file=sys.stderr)
    raise Failure('sudo refused the password three times; nothing was written')


def base_kit(device, surface, stamp):
    """The base kit (private/baseline): the booted ESP's config.plist and kexts, pulled when there is none."""
    kit = surface.BASELINE
    if (kit / 'kit.json').exists():
        return kit / 'config.plist', f'kept {kit.relative_to(ROOT)} ({json.loads((kit / "kit.json").read_text())["name"]})'
    pulled = device.pull_esp(surface, ROOT / 'private/esp-pulls' / stamp)
    oc = pathlib.Path(pulled) / 'EFI/OC'
    if not (oc / 'config.plist').is_file():
        raise Failure(f'the pulled ESP has no EFI/OC/config.plist ({pulled})')
    tmp = kit.with_name(kit.name + '.tmp')
    shutil.rmtree(tmp, ignore_errors=True)
    tmp.mkdir(parents=True)
    shutil.copy2(oc / 'config.plist', tmp / 'config.plist')
    if (oc / 'Kexts').is_dir():
        shutil.copytree(oc / 'Kexts', tmp / 'Kexts', symlinks=True)
    meta = {'name': f'esp-{stamp}', 'holder': 'bootstrap', 'risk': 'attended',
            'description': 'The ESP this machine booted from, pulled by tools/bigsurf.py bootstrap: the base for '
                           'kits built here.',
            'expect': ['The running system, unchanged'],
            'pulled': str(pathlib.Path(pulled).relative_to(ROOT))}
    (tmp / 'kit.json').write_text(json.dumps(meta, indent=2) + '\n')
    tmp.rename(kit)
    return kit / 'config.plist', f'pulled the booted ESP into {kit.relative_to(ROOT)} ({meta["name"]})'


def identity_mismatch(smbios, kept, found):
    """Platform ID2: why private/smbios.plist and the booted ESP disagree, by key names, models and fingerprints
    (tools/identity.py), never by value; names the private/identity file the ESP carries when there is one."""
    spec = importlib.util.spec_from_file_location('bigsurf_identity', TOOLS / 'identity.py')
    ident = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(ident)
    keys = [k for k in IDENTITY_KEYS if kept.get(k) != found.get(k)]
    line = (f'{smbios.relative_to(ROOT)} ({kept.get("SystemProductName")} {ident.fingerprint(kept)}) differs from the '
            f'identity on the booted ESP ({found.get("SystemProductName")} {ident.fingerprint(found)}) in '
            f'{", ".join(keys) or "keys outside the identity"}; it is left as it is')
    directory = smbios.parent / 'identity'
    match = next((p for p in sorted(directory.glob('*.plist')) if ident.fingerprint(plistlib.loads(p.read_bytes()))
                  == ident.fingerprint(found)), None) if directory.is_dir() else None
    if match is not None:
        return (f'{line}. The ESP carries {match.relative_to(ROOT)} (an identity switch, Platform ID4): move '
                f'{smbios.relative_to(ROOT)} to {directory.relative_to(ROOT)}/{kept.get("SystemProductName")}.plist, '
                f'copy {match.relative_to(ROOT)} to {smbios.relative_to(ROOT)} (mode 0600) and rerun bootstrap')
    return (f'{line}. Either this clone holds another machine\'s identity or the ESP was switched without it: '
            'compare with python3 -I tools/identity.py fingerprint')


def identity(config_path, smbios):
    generic = plistlib.loads(config_path.read_bytes()).get('PlatformInfo', {}).get('Generic', {})
    missing = [k for k in IDENTITY_KEYS if k not in generic]
    if missing:
        raise Failure(f'{config_path} PlatformInfo.Generic lacks {", ".join(missing)}')
    found = {k: generic[k] for k in IDENTITY_KEYS}
    if smbios.exists():
        kept = plistlib.loads(smbios.read_bytes())
        if kept != found:
            raise Failure(identity_mismatch(smbios, kept, found))
        return f'{smbios.relative_to(ROOT)} matches the booted ESP'
    write_private(smbios, plistlib.dumps(found))
    return f'wrote {smbios.relative_to(ROOT)} from the booted ESP (mode 0600)'


def bootstrap(device=None, surface=None, now=None):
    device = device or Device()
    surface = surface or load_surface()
    stamp = (now or datetime.datetime.now)().strftime('%Y%m%d-%H%M%S')
    access_path = surface.ACCESS
    old = read_access(access_path)
    if old is not None and old.get('on_device') is not True:
        raise Failure(f'{access_path.relative_to(ROOT)} drives the Surface from another machine (host '
                      f'{old.get("host")!r}, no "on_device"); bootstrap runs only in a clone on the Surface itself')
    disk, guid = booted_esp(device, surface)
    say('ok', 'booted through OpenCore', f'{disk.split("_")[0]} ESP {guid}')
    user = device.user()
    say('ok', 'loopback', ensure_loopback(device, user))
    password, how = sudo_password(device, user, old)
    say('ok', 'sudo', how)
    access = dict(old or {})
    access.update({'user': user, 'host': LOOPBACK_HOST, 'on_device': True, 'sudo_password': password})
    access[disk] = {**access.get(disk, {}), 'esp': guid}
    write_private(access_path, (json.dumps(access, indent=2, sort_keys=True) + '\n').encode())
    say('ok', 'access file', f'{access_path.relative_to(ROOT)} (mode 0600, on_device, host {LOOPBACK_HOST})')
    device.install_helper(surface)
    say('ok', 'root helper', surface.HELPER)
    config, how = base_kit(device, surface, stamp)
    say('ok', 'base kit', how)
    say('ok', 'identity', identity(config, ROOT / 'private/smbios.plist'))
    print('bootstrap done; next: python3 -I tools/bigsurf.py doctor')
    return 0


def doctor(device=None, surface=None):
    device = device or Device()
    surface = surface or load_surface()
    missing = []

    def report(ok, what, detail='', need=True):
        say('ok' if ok else ('MISSING' if need else 'no'), what, detail)
        if need and not ok:
            missing.append(what)

    link = ROOT / 'CLAUDE.md'
    report(link.is_symlink() and os.readlink(link) == 'AGENTS.md', 'CLAUDE.md', 'link to AGENTS.md')
    access = read_access(surface.ACCESS)
    on_device = bool(access and access.get('on_device') is True)
    if access is None:
        report(False, 'access file', f'{surface.ACCESS.relative_to(ROOT)}: run bootstrap on the Surface, or copy '
                                     'config/surface-access.example.json on the development Mac')
    else:
        mode = stat.S_IMODE(surface.ACCESS.stat().st_mode)
        report(mode == 0o600, 'access file', f'mode {mode:04o}, ' + (
            f'on the Surface itself (host {access.get("host")})' if on_device
            else f'drives the Surface over ssh (host {access.get("host")})'))
    kind = 'ssh'
    if access is not None:
        try:
            kind = surface.surface_transport.kind_of(access)
            report(True, 'transport', surface.surface_transport.transport(access).describe())
        except surface.surface_transport.TransportError as e:
            report(False, 'transport', str(e))
    if on_device or access is None:
        line = device.nvram(surface.BOOT_PATH_VAR)
        report(bool(line), 'booted through OpenCore', 'boot-path present' if line else 'no boot-path in NVRAM',
               need=on_device)
    if on_device:
        local, seen = device.boot_session(), device.loopback_session(access.get('user'))
        report(bool(seen) and seen == local, 'loopback', 'ssh to localhost reaches this boot' if seen == local
               else 'ssh to localhost fails or reaches another boot: rerun bootstrap', need=kind == 'ssh')
        report(device.path_exists(surface.HELPER), 'root helper', surface.HELPER)
        guard = device.command(['/usr/sbin/sysctl', '-n', SCHED_GUARD_SYSCTL])
        if guard:   # BigSurfSched is loaded: is it off because of its boot guard (#894)?
            ok, words = sched_guard_reading(guard)
            report(ok, 'scheduler guard', words)
    report((surface.BASELINE / 'kit.json').exists(), 'base kit', str(surface.BASELINE.relative_to(ROOT)),
           need=on_device)
    smbios = ROOT / 'private/smbios.plist'
    report(smbios.exists(), 'identity', str(smbios.relative_to(ROOT)), need=on_device)
    report(True, 'host', (device.command(['/usr/bin/uname', '-m']) or '?') + ', developer dir ' +
           (device.command(['/usr/bin/xcode-select', '-p']) or 'none'))
    toolchain = load_toolchain()
    try:
        _, found = toolchain.facts(run=device.toolchain_run)
        reason = toolchain.check(found, json.loads(toolchain.PROFILE.read_text())['kext'])
        report(reason is None, 'kext toolchain', reason or
               f'{found["kind"]}, {found["clang"]}, macOS SDK {found["sdk_version"]} ({found["sdk_build"]})')
        xe = toolchain.check(found, json.loads(toolchain.PROFILE.read_text())['xe'])
        report(xe is None, 'xe toolchain', xe or f'{found["clang"]}: build xe can run', need=False)
    except toolchain.ToolchainError as e:
        report(False, 'kext toolchain', str(e))
    rows, comps = lock_rows(), components()['components']
    for cid, comp in comps.items():
        if comp.get('blocked'):
            report(False, f'build {cid}', 'blocked: ' + comp['blocked'], need=False)
            continue
        if comp.get('build_of'):   # installs part of another component's build
            continue
        lacking = []
        for item in comp['inputs']:
            if item == 'boot-kc':
                if not boot_kc(on_device).is_file():
                    lacking.append('boot-kc')
                continue
            kind, dest, _ = unpack_spec(rows[item])
            if not (ROOT / rows[item]['path']).is_file() or (kind and not (stamped(rows[item]) and dest.exists())):
                lacking.append(item)
        lacking += [f'refs/{name}' for name in unpinned_refs(comp.get('refs', []))]
        fetchable = [i for i in lacking if i != 'boot-kc']
        why = ([f'{", ".join(fetchable)} (python3 -I tools/bigsurf.py fetch {cid})'] if fetchable else []) + (
            [f'the Boot kernel collection {boot_kc(on_device)}'] if 'boot-kc' in lacking else [])
        report(not lacking, f'build {cid}', 'inputs in place' if not lacking else 'needs ' + '; '.join(why),
               need=False)
    if missing:
        print('missing: ' + ', '.join(missing))
        return 1
    print('nothing missing')
    return 0


# -- inputs and builds (Repo R2, #828)

def lock_rows():
    rows = {}
    for number, line in enumerate((ROOT / 'config/inputs.lock').read_text().splitlines(), 1):
        if not line.strip() or line.startswith('#'):
            continue
        fields = line.split('\t')
        if len(fields) != 5 or not re.fullmatch(r'[0-9a-f]{64}', fields[2]):
            raise Failure(f'config/inputs.lock:{number}: expected id, path, sha256, url, unpack')
        rid, path, sha, url, unpack = fields
        rows[rid] = {'id': rid, 'path': path, 'sha256': sha, 'url': url, 'unpack': unpack}
    return rows


def components():
    return json.loads((ROOT / 'config/components.json').read_text())


def sha256_file(path):
    digest = hashlib.sha256()
    with open(path, 'rb') as stream:
        for block in iter(lambda: stream.read(1 << 20), b''):
            digest.update(block)
    return digest.hexdigest()


def unpack_spec(row):
    """(kind, destination path, only-list) of a lock row's unpack field; kind None for "-"."""
    if row['unpack'] == '-':
        return None, None, None
    kind, _, rest = row['unpack'].partition(':')
    dest, _, only = rest.partition(':')
    if kind not in ('tar', 'zip', 'kdk') or not dest:
        raise Failure(f'config/inputs.lock {row["id"]}: unknown unpack {row["unpack"]!r}')
    return kind, ROOT / dest, [o for o in only.split(',') if o] or None


def stamp_path(row):
    return ROOT / 'build/.bigsurf-inputs' / f'{row["id"]}.json'


def stamped(row):
    try:
        return json.loads(stamp_path(row).read_text()).get('sha256') == row['sha256']
    except (OSError, ValueError):
        return False


def write_stamp(row, how):
    path = stamp_path(row)
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(json.dumps({'sha256': row['sha256'], 'unpack': row['unpack'], 'how': how}) + '\n')


def cache_index(caches):
    """File name -> paths under the --cache directories."""
    index = {}
    for cache in caches:
        for base, dirs, files in os.walk(cache):
            for name in files:
                index.setdefault(name, []).append(pathlib.Path(base, name))
    return index


class Fetcher:
    """Where an input comes from: a cache file with the pinned hash, else its URL. Tests replace download."""

    def __init__(self, caches=(), network=True):
        self.index, self.network = cache_index(caches), network

    def copy(self, source, target):
        if run(['/bin/cp', '-c', source, target], timeout=3600)[0]:
            shutil.copyfile(source, target)

    def download(self, url, target):
        rc, _, err = run(['/usr/bin/curl', '-fsSL', '--retry', '3', '--proto', '=https', '-o', target, url],
                         timeout=7200)
        if rc:
            raise Failure(f'download of {url} failed: {err.decode(errors="replace").strip()}')

    def place(self, row):
        """Puts the row's file at its path; returns how. Refuses a file there with another hash."""
        target = ROOT / row['path']
        if target.exists():
            if sha256_file(target) != row['sha256']:
                raise Failure(f'{row["path"]} is there with another sha256 than config/inputs.lock; move it away')
            return 'present'
        target.parent.mkdir(parents=True, exist_ok=True)
        part = target.with_name(target.name + '.part')
        for candidate in self.index.get(target.name, []):
            if sha256_file(candidate) == row['sha256']:
                self.copy(candidate, part)
                if sha256_file(part) != row['sha256']:
                    part.unlink()
                    raise Failure(f'copy of {candidate} changed on the way')
                part.replace(target)
                return f'from cache {candidate}'
        if not self.network:
            raise Failure(f'{row["id"]}: no file with its sha256 in the caches, and --no-network')
        part.unlink(missing_ok=True)
        self.download(row['url'], part)
        got = sha256_file(part)
        if got != row['sha256']:
            part.unlink()
            raise Failure(f'{row["url"]} has sha256 {got}, not the pinned {row["sha256"]}')
        part.replace(target)
        return f'downloaded {row["url"]}'

    def refs(self, names):
        """tools/fetch-refs.sh for NAMES only (BIGSURF_REF_FILTER): shallow sparse checkouts at the pinned commits."""
        env = dict(os.environ, BIGSURF_REF_FILTER=','.join(names))
        if subprocess.run(['/bin/sh', str(TOOLS / 'fetch-refs.sh')], cwd=ROOT, env=env).returncode:
            raise Failure(f'tools/fetch-refs.sh failed for {", ".join(names)} (its output is above)')


def link_escapes(rel, linkname):
    target = pathlib.PurePosixPath(linkname)
    if target.is_absolute():
        return True
    depth = len(rel.parent.parts)
    for part in target.parts:
        depth += -1 if part == '..' else 0 if part == '.' else 1
        if depth < 0:
            return True
    return False


def tar_members(archive, only):
    """(member, relative path) for every entry below the archive's top directory, filtered by ONLY. Refuses
    absolute or escaping paths, links leaving the tree, hard links and special files."""
    out = []
    for member in archive.getmembers():
        parts = pathlib.PurePosixPath(member.name).parts[1:]
        if not parts:
            continue
        rel = pathlib.PurePosixPath(*parts)
        if rel.is_absolute() or '..' in parts:
            raise Failure(f'unsafe archive member {member.name}')
        if only and not any(str(rel) == o.rstrip('/') or str(rel).startswith(o if o.endswith('/') else o + '/')
                            for o in only):
            continue
        if member.issym():
            if link_escapes(rel, member.linkname):
                raise Failure(f'archive link {member.name} -> {member.linkname} leaves the tree')
        elif not (member.isfile() or member.isdir()):
            raise Failure(f'archive member {member.name} is not a file, directory or symbolic link')
        out.append((member, rel))
    return out


def zip_members(archive):
    """(info, relative path) for every entry of a zip that has no top directory (the OpenCore release). Refuses
    absolute or escaping paths and anything but files and directories."""
    out = []
    for info in archive.infolist():
        rel = pathlib.PurePosixPath(info.filename)
        if rel.is_absolute() or '..' in rel.parts:
            raise Failure(f'unsafe archive member {info.filename}')
        mode = info.external_attr >> 16
        if info.is_dir():
            out.append((info, rel))
            continue
        if mode and not stat.S_ISREG(mode):
            raise Failure(f'archive member {info.filename} is not a file or directory')
        out.append((info, rel))
    return out


def tree_matches(archive_path, dest, only, kind='tar'):
    """True when DEST holds exactly the archive's selected entries with the same bytes and link targets."""
    expected = {}
    if kind == 'zip':
        with zipfile.ZipFile(archive_path) as archive:
            for info, rel in zip_members(archive):
                if not info.is_dir():
                    expected[str(rel)] = ('f', hashlib.sha256(archive.read(info)).hexdigest())
    else:
        with tarfile.open(archive_path) as archive:
            for member, rel in tar_members(archive, only):
                if member.isfile():
                    expected[str(rel)] = ('f', hashlib.sha256(archive.extractfile(member).read()).hexdigest())
                elif member.issym():
                    expected[str(rel)] = ('l', member.linkname)
    actual = {}
    for path in dest.rglob('*'):
        rel = str(path.relative_to(dest))
        if path.is_symlink():
            actual[rel] = ('l', os.readlink(path))
        elif path.is_file():
            actual[rel] = ('f', sha256_file(path))
    return actual == expected


def extract_zip(archive_path, dest):
    tmp = dest.with_name(dest.name + '.tmp')
    shutil.rmtree(tmp, ignore_errors=True)
    tmp.mkdir(parents=True)
    with zipfile.ZipFile(archive_path) as archive:
        for info, rel in zip_members(archive):
            path = tmp / rel
            if info.is_dir():
                path.mkdir(parents=True, exist_ok=True)
                continue
            path.parent.mkdir(parents=True, exist_ok=True)
            with archive.open(info) as source, open(path, 'wb') as out:
                shutil.copyfileobj(source, out)
            os.chmod(path, 0o755 if (info.external_attr >> 16) & 0o111 else 0o644)
    tmp.rename(dest)


def extract(archive_path, dest, only):
    tmp = dest.with_name(dest.name + '.tmp')
    shutil.rmtree(tmp, ignore_errors=True)
    tmp.mkdir(parents=True)
    with tarfile.open(archive_path) as archive:
        for member, rel in tar_members(archive, only):
            path = tmp / rel
            if member.isdir():
                path.mkdir(parents=True, exist_ok=True)
            elif member.issym():
                path.parent.mkdir(parents=True, exist_ok=True)
                os.symlink(member.linkname, path)
            else:
                path.parent.mkdir(parents=True, exist_ok=True)
                with archive.extractfile(member) as source, open(path, 'wb') as out:
                    shutil.copyfileobj(source, out)
                os.chmod(path, 0o755 if member.mode & 0o111 else 0o644)
    tmp.rename(dest)


def kdk_matches(dest):
    """The KDK files the display and accel builds pin (drivers/Display/target-profile.json kdk_files)."""
    pinned = json.loads((ROOT / 'drivers/Display/target-profile.json').read_text())['kdk_files']
    payload = dest / 'KDK.pkg/Payload'
    return all((payload / rel).is_file() and sha256_file(payload / rel) == sha for rel, sha in pinned.items())


def expand_kdk(dmg, dest):
    mount = pathlib.Path(tempfile.mkdtemp(prefix='bigsurf-kdk-'))
    tmp = dest.with_name(dest.name + '.tmp')
    shutil.rmtree(tmp, ignore_errors=True)
    rc, _, err = run(['/usr/bin/hdiutil', 'attach', '-nobrowse', '-readonly', '-noautoopen', '-mountpoint', mount,
                      dmg], timeout=600)
    if rc:
        raise Failure(f'hdiutil attach {dmg} failed: {err.decode(errors="replace").strip()}')
    try:
        rc, _, err = run(['/usr/sbin/pkgutil', '--expand-full', mount / 'KernelDebugKit.pkg', tmp], timeout=3600)
        if rc:
            raise Failure(f'pkgutil --expand-full failed: {err.decode(errors="replace").strip()}')
    finally:
        run(['/usr/bin/hdiutil', 'detach', mount], timeout=300)
        shutil.rmtree(mount, ignore_errors=True)
    if not kdk_matches(tmp):
        raise Failure(f'the expanded KDK does not hold the files drivers/Display/target-profile.json pins ({tmp})')
    tmp.rename(dest)


def unpack(row):
    kind, dest, only = unpack_spec(row)
    if kind is None:
        return None
    if stamped(row) and dest.exists():
        return f'{dest.relative_to(ROOT)} already unpacked'
    archive = ROOT / row['path']
    if dest.exists():
        same = tree_matches(archive, dest, only, kind) if kind in ('tar', 'zip') else kdk_matches(dest)
        if not same:
            raise Failure(f'{dest.relative_to(ROOT)} differs from {row["path"]}; move it away and fetch again')
        write_stamp(row, 'verified existing tree')
        return f'{dest.relative_to(ROOT)} verified against {row["path"]}'
    if kind == 'tar':
        extract(archive, dest, only)
    elif kind == 'zip':
        extract_zip(archive, dest)
    else:
        expand_kdk(archive, dest)
    write_stamp(row, 'unpacked')
    return f'unpacked into {dest.relative_to(ROOT)}'


def selected_rows(ids, every):
    rows, comps = lock_rows(), components()['components']
    if every:
        return list(rows.values())
    wanted = []
    for item in ids or [c for c in comps if not comps[c].get('blocked')]:
        item = comps[item].get('build_of', item) if item in comps else item
        if item in comps and comps[item].get('blocked'):
            raise Failure(f'{item} is blocked: {comps[item]["blocked"]}')
        names = [i for i in comps[item]['inputs'] + install_inputs(comps[item]) if i in rows] if item in comps \
            else [item] if item in rows else None
        if names is None:
            raise Failure(f'{item} is neither a component of config/components.json nor an id of config/inputs.lock')
        wanted += [rows[n] for n in names if rows[n] not in wanted]
    return wanted


# -- references (Repo R5 #831): refs/ checkouts a build reads as data (the xe build: vendored-file provenance, pins
# and firmware), placed by tools/fetch-refs.sh at their refs.lock pins. Nothing in refs/ is run or imported.

def ref_rows():
    rows = {}
    for line in (ROOT / 'refs.lock').read_text().splitlines():
        if line.strip() and not line.startswith('#'):
            name, url, ref, commit, paths = line.split('\t')
            rows[name] = {'url': url, 'ref': ref, 'commit': commit, 'paths': paths}
    return rows


def ref_head(name):
    """The commit refs/NAME has checked out, read from its .git files (tools/fetch-refs.sh leaves a detached
    HEAD), or None."""
    git = ROOT / 'refs' / name / '.git'
    try:
        head = (git / 'HEAD').read_text().strip()
        if head.startswith('ref: '):
            head = (git / head[5:]).read_text().strip()
    except OSError:
        return None
    return head if re.fullmatch(r'[0-9a-f]{40}', head) else None


def unpinned_refs(names):
    """The NAMES whose refs/ checkout is missing or not at its refs.lock commit."""
    if not names:
        return []
    rows = ref_rows()
    unknown = [n for n in names if n not in rows]
    if unknown:
        raise Failure(f'refs.lock has no {", ".join(unknown)}')
    return [n for n in names if ref_head(n) != rows[n]['commit']]


def selected_refs(ids, every):
    comps = components()['components']
    picked = comps if every or not ids else {i: comps[i] for i in ids if i in comps}
    return list(dict.fromkeys(r for c in picked.values() if not c.get('blocked') for r in c.get('refs', [])))


def fetch(ids=(), caches=(), network=True, every=False, fetcher=None):
    fetcher = fetcher or Fetcher(caches, network)
    for row in selected_rows(ids, every):
        say('ok', row['id'], fetcher.place(row))
        done = unpack(row)
        if done:
            say('ok', row['id'], done)
    refs = selected_refs(ids, every)
    if refs:
        missing = unpinned_refs(refs)
        if missing:
            if not network:
                raise Failure(f'refs/{", refs/".join(missing)} not at the refs.lock pins, and --no-network')
            fetcher.refs(refs)
            still = unpinned_refs(refs)
            if still:
                raise Failure(f'tools/fetch-refs.sh left refs/{", refs/".join(still)} off the refs.lock pins')
        say('ok', 'refs', f'{", ".join(refs)} at the refs.lock pins' + (f' (fetched {", ".join(missing)})'
                                                                        if missing else ''))
    return 0


# Inputs an install kind needs besides the build's own: an ESP kit is checked by OpenCore's ocvalidate.
INSTALL_INPUTS = {'esp-kext': ['opencore']}


def install_inputs(comp):
    return [i for kind in comp.get('install', {}) for i in INSTALL_INPUTS.get(kind, [])]


def boot_kc(on_device):
    paths = components()['boot_kc']
    return pathlib.Path(paths['device']) if on_device else ROOT / paths['capture']


def git(*args):
    rc, out, err = run(['git', '-C', ROOT, *args])
    if rc:
        raise Failure(f'git {" ".join(args)} failed: {err.decode(errors="replace").strip()}')
    return out.decode().strip()


def build_steps(comp):
    """The build commands of comp: "build" is one argv, or a list of argvs run in order into one output directory
    (each writes its own subdirectory of {output}, such as lpss's gpio/, i2c/, hid/ and buttons/)."""
    steps = comp['build']
    return [list(step) for step in steps] if steps and isinstance(steps[0], list) else [list(steps)]


PLACEHOLDER = re.compile(r'\{([a-z_:0-9A-Z-]+)\}')


def build_deps(comp):
    """Components whose build comp's commands read ({build:ID}), in the order they appear."""
    return list(dict.fromkeys(m.group(1)[6:] for step in build_steps(comp) for arg in step
                              for m in PLACEHOLDER.finditer(arg) if m.group(1).startswith('build:')))


def build(cid, developer_dir=None, on_device=None):
    comps = components()['components']
    if cid not in comps:
        raise Failure(f'no component {cid!r}; config/components.json has {", ".join(comps)}')
    if comps[cid].get('build_of'):
        return build(comps[cid]['build_of'], developer_dir, on_device)
    comp, rows = comps[cid], lock_rows()
    if comp.get('blocked'):
        raise Failure(f'{cid} is blocked: {comp["blocked"]}')
    if on_device is None:
        access = read_access(ROOT / 'private/surface-access.json')
        on_device = bool(access and access.get('on_device') is True)
    values = {'boot_kc': str(boot_kc(on_device)), 'root': str(ROOT)}
    for item in comp['inputs']:
        if item == 'boot-kc':
            if not pathlib.Path(values['boot_kc']).is_file():
                raise Failure(f'{cid} needs the Boot kernel collection {values["boot_kc"]}')
            continue
        row = rows[item]
        kind, dest, _ = unpack_spec(row)
        if not (ROOT / row['path']).is_file() or (kind and not (stamped(row) and dest.exists())):
            raise Failure(f'{cid} needs {item}: run python3 -I tools/bigsurf.py fetch {cid}')
        if dest:
            values[f'unpacked:{item}'] = str(dest)
    unpinned = unpinned_refs(comp.get('refs', []))
    if unpinned:
        raise Failure(f'{cid} reads refs/{", refs/".join(unpinned)} at the refs.lock pins: '
                      f'run python3 -I tools/bigsurf.py fetch {cid}')
    for dep in build_deps(comp):   # a build another component's build is checked against: this commit's
        try:
            path, _ = find_build(dep, on_device)
        except Failure:
            raise Failure(f'{cid} reads the {dep} build of this commit: run python3 -I tools/bigsurf.py build {dep} first')
        values[f'build:{dep}'] = str(path)
    builder = 'surface' if on_device else 'mac'
    name = f'{cid}-{git("rev-parse", "--short=8", "HEAD")}-{builder}'
    dirty = git('status', '--porcelain', '--', *comp['sources'])
    if dirty:
        name += '-dirty-' + datetime.datetime.now().strftime('%Y%m%d-%H%M%S')
    output = ROOT / 'build' / name
    if (output / 'bigsurf-build.json').is_file():
        say('ok', cid, f'already built at this commit: {output.relative_to(ROOT)}')
        return 0
    for stale in (output, output.with_name(output.name + '.work')):   # build-xe.py and build-accel.py work beside it
        if stale.exists():   # a build of this name that failed or was cut off: bigsurf.py names it, so it goes
            shutil.rmtree(stale)
            say('ok', cid, f'removed the unfinished {stale.relative_to(ROOT)}')
    values['output'] = str(output)
    steps = build_steps(comp)
    argvs = []
    for step in steps:
        argv = [sys.executable, '-I', str(ROOT / step[0])] + [
            PLACEHOLDER.sub(lambda m: values[m.group(1)], arg) for arg in step[1:]]
        argvs.append(argv + (['--developer-dir', developer_dir] if developer_dir else []))
    if len(steps) > 1:
        output.mkdir(parents=True)
    log = ROOT / 'build' / f'{name}.log'
    log.parent.mkdir(parents=True, exist_ok=True)
    with log.open('wb') as stream:
        for step, argv in zip(steps, argvs):
            with subprocess.Popen(argv, cwd=ROOT, stdout=subprocess.PIPE, stderr=subprocess.STDOUT) as proc:
                for chunk in iter(lambda: proc.stdout.read1(65536), b''):
                    stream.write(chunk)
                    sys.stdout.buffer.write(chunk)
                    sys.stdout.flush()
                rc = proc.wait()
            if rc:
                raise Failure(f'{step[0]} exited {rc}; log {log.relative_to(ROOT)}')
    record = {'component': cid, 'commit': git('rev-parse', 'HEAD'), 'builder': builder, 'dirty': bool(dirty),
              'argv': [str(a) for a in argvs[0][2:]] if len(argvs) == 1 else [[str(a) for a in v[2:]] for v in argvs],
              'inputs': {i: rows[i]['sha256'] for i in comp['inputs'] if i in rows},
              'builds': {dep: str(pathlib.Path(values[f'build:{dep}']).relative_to(ROOT)) for dep in build_deps(comp)},
              'refs': {name: ref_rows()[name]['commit'] for name in comp.get('refs', [])},
              'products': {}}
    for key in ('builds', 'refs'):
        if not record[key]:
            del record[key]
    for product in comp['products']:
        path = output / product
        if not path.exists():
            raise Failure(f'{cid}: the build did not produce {product}')
        if product.endswith('.kext'):
            binary = path / 'Contents/MacOS' / pathlib.PurePosixPath(product).stem
            record['products'][product] = {'uuid': load_surface().macho_uuid(binary.read_bytes()),
                                           'sha256': sha256_file(binary)}
        else:
            record['products'][product] = {'sha256': sha256_file(path)}
    (output / 'bigsurf-build.json').write_text(json.dumps(record, indent=2, sort_keys=True) + '\n')
    for product, facts in record['products'].items():
        say('ok', product, ' '.join(f'{k} {v}' for k, v in sorted(facts.items())))
    print(f'built {output.relative_to(ROOT)}')
    return 0


# -- installs (Repo R3 #829, R4 #830)

INSTALLS = 'private/bigsurf-installs.json'


def load_tool(name, filename):
    spec = importlib.util.spec_from_file_location(name, TOOLS / filename)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def is_on_device():
    access = read_access(ROOT / 'private/surface-access.json')
    return bool(access and access.get('on_device') is True)


def find_build(cid, on_device, build_dir=None, variants=()):
    """(directory, bigsurf-build.json) of the build to install: BUILD_DIR, else this commit's clean build by this
    builder, else its newest dirty one. A BUILD_DIR may also be a build of one of VARIANTS (components that build
    another variant of CID's product, installed as CID)."""
    if build_dir:
        path = pathlib.Path(build_dir).resolve()
    else:
        prefix = f'{cid}-{git("rev-parse", "--short=8", "HEAD")}-{"surface" if on_device else "mac"}'
        found = [ROOT / 'build' / prefix] if (ROOT / 'build' / prefix / 'bigsurf-build.json').is_file() else sorted(
            p.parent for p in (ROOT / 'build').glob(prefix + '-dirty-*/bigsurf-build.json'))
        if not found:
            raise Failure(f'no build of {cid} at this commit (build/{prefix}): run python3 -I tools/bigsurf.py build {cid}')
        path = found[-1]
    try:
        record = json.loads((path / 'bigsurf-build.json').read_text())
    except (OSError, ValueError) as e:
        raise Failure(f'{path} has no readable bigsurf-build.json ({e})')
    if record.get('component') != cid and not (build_dir and record.get('component') in variants):
        raise Failure(f'{path} is a build of {record.get("component")!r}, not {cid}')
    return path, record


def read_installs():
    try:
        return json.loads((ROOT / INSTALLS).read_text())
    except (OSError, ValueError):
        return {}


def write_installs(state):
    path = ROOT / INSTALLS
    path.parent.mkdir(parents=True, exist_ok=True)
    tmp = path.with_suffix('.tmp')
    tmp.write_text(json.dumps(state, indent=2, sort_keys=True) + '\n')
    tmp.replace(path)


def bundle_tree(root):
    """{relative path: sha256} of a bundle, leaving out the AppleDouble and Finder files macOS writes on FAT (and tar
    carries)."""
    return {str(p.relative_to(root)): sha256_file(p) for p in sorted(root.rglob('*')) if p.is_file() and not
            any(part.startswith('._') or part == '.DS_Store' for part in p.relative_to(root).parts)}


def same_tree(a, b):
    """Same files and bytes (see bundle_tree)."""
    return a.is_dir() and b.is_dir() and bundle_tree(a) == bundle_tree(b)


def esp_bundles(comp):
    names = comp.get('install', {}).get('esp-kext', [])
    return [names] if isinstance(names, str) else list(names)


def link_order(bundles, prepare, order_after=None):
    """BUNDLES (built bundle paths) with every bundle after the ones of the set it links or must follow
    (prepare.placed_after: OSBundleLibraries, then order_after), otherwise in the order given; refuses a cycle."""
    infos = {b: plistlib.loads((b / 'Contents/Info.plist').read_bytes()) for b in bundles}
    ids = {info.get('CFBundleIdentifier'): b for b, info in infos.items()}
    ordered, pending = [], list(bundles)
    while pending:
        for b in pending:
            if not [ids[d] for d in prepare.placed_after(infos[b], order_after) if ids.get(d) in pending and ids[d] != b]:
                ordered.append(b)
                pending.remove(b)
                break
        else:
            raise Failure('cyclic dependencies among ' + ', '.join(b.name for b in pending))
    return ordered


MH_EXECUTE = 2
QUALIFIER = 'BigSurfI2CQualification'
VOODOOINPUT = 'as.acidanthera.voodoo.driver.VoodooInput'


def codesign_verify(path):
    """codesign --verify --strict of PATH (base system /usr/bin/codesign); the reason when it fails, else None."""
    proc = subprocess.run(['/usr/bin/codesign', '--verify', '--strict', str(path)], capture_output=True, text=True)
    return ((proc.stderr or proc.stdout).strip() or f'exit {proc.returncode}') if proc.returncode else None


def thin_x86_64(path, filetype):
    """Whether PATH is a thin x86_64 Mach-O of FILETYPE (read from the header: lipo is a shim on the Surface)."""
    import struct
    head = pathlib.Path(path).read_bytes()[:16]
    if len(head) < 16:
        return False
    magic, cpu, _, kind = struct.unpack('<4I', head)
    return (magic, cpu, kind) == (0xfeedfacf, 0x01000007, filetype)


def bundle_info(bundle):
    return plistlib.loads((pathlib.Path(bundle) / 'Contents/Info.plist').read_bytes())


def guard_touch(comp, build_dir, bundles, kit=None, base=None):
    """The production touch checks tools/prepare-ef-kit.py made for a kit with BigSurfI2CHID. Before the kit
    (kit None): the set has the controller and the patched VoodooInput, VoodooInput has the trackpoint opt-out
    (BigSurfOptionalTrackpoint and the VoodooInputTrackpointEnabled string), and the build's pen helper is a thin
    x86_64 executable that passes codesign --verify --strict. After (kit, base): no enabled BigSurfI2CQualification
    personality with EnableQualification matches anything but MSHW0585, so production owns MSHW0584 alone."""
    if kit is None:
        ids = {bundle_info(b).get('CFBundleIdentifier'): b for b in bundles}
        if not {'com.alexandred.VoodooI2C', VOODOOINPUT, 'org.bigsurf.I2CHID'} <= set(ids):
            raise Failure('a touch/pen kit needs the explicit controller (VoodooI2C), patched VoodooInput and BigSurfI2CHID')
        info = bundle_info(ids[VOODOOINPUT])
        binary = ids[VOODOOINPUT] / 'Contents/MacOS' / info['CFBundleExecutable']
        if info.get('BigSurfOptionalTrackpoint') is not True:
            raise Failure(f'{ids[VOODOOINPUT].name} lacks BigSurfOptionalTrackpoint (the trackpoint opt-out)')
        data = binary.read_bytes()
        if b'\0VoodooInputTrackpointEnabled\0' not in data:
            raise Failure(f'{binary.name} lacks the VoodooInputTrackpointEnabled opt-out')
        helper = build_dir / comp.get('provision_dir', '') / 'bigsurf-pen-session'
        if not helper.is_file() or not thin_x86_64(helper, MH_EXECUTE):
            raise Failure(f'the touch/pen kit needs the pen helper {helper.relative_to(ROOT)}, a thin x86_64 executable')
        why = codesign_verify(helper)
        if why:
            raise Failure(f'{helper.relative_to(ROOT)} fails codesign --verify --strict: {why}')
        return
    config = plistlib.loads((kit / 'config.plist').read_bytes())
    for e in config['Kernel']['Add']:
        if not e.get('Enabled'):
            continue
        plist = next((d / e['BundlePath'] / 'Contents/Info.plist' for d in (kit / 'Kexts', base / 'OC/Kexts')
                      if (d / e['BundlePath'] / 'Contents/Info.plist').is_file()), None)
        for personality in ((plistlib.loads(plist.read_bytes()) if plist else {}).get('IOKitPersonalities') or {}).values():
            if personality.get('IOClass') == QUALIFIER and personality.get('EnableQualification') and \
                    personality.get('IOPropertyMatch') != {'IOName': 'MSHW0585'}:
                raise Failure(f'{e["BundlePath"]}: the exclusive {QUALIFIER} would overlap production MSHW0584')


TYPECOVER_SET = {'VoodooInput': VOODOOINPUT, 'VoodooSerial': 'com.xavier.VoodooSerial',
                 'TypeCoverSAM': 'org.bigsurf.TypeCoverSAM', 'TypeCoverHID': 'org.bigsurf.TypeCoverHID'}


def guard_typecover(comp, build_dir, bundles, kit=None, base=None):
    """The set checks of tools/prepare-typecover.py. Before the kit: every input the build's manifest.json
    froze still has its hash, each of the four bundles matches its manifest hashes and identity, is a thin x86_64
    kext and does not link the legacy org.coolstar.VoodooGPIO, and the four pass
    drivers/TypeCover/build/validation.py validate_versions. After: the kit enables a VoodooInput with the
    trackpoint opt-out (the touch build's, from install lpss), which TypeCoverHID uses and follows."""
    if kit is None:
        try:
            manifest = json.loads((build_dir / 'manifest.json').read_text())
        except (OSError, ValueError) as e:
            raise Failure(f'{build_dir.relative_to(ROOT)} has no readable manifest.json ({e})')
        for rel, expected in manifest['inputs'].items():
            if not (ROOT / rel).is_file() or sha256_file(ROOT / rel) != expected:
                raise Failure(f'build input changed: {rel}; rebuild typecover')
        infos = []
        for name, identifier in TYPECOVER_SET.items():
            bundle = build_dir / f'{name}.kext'
            info, binary = bundle_info(bundle), bundle / 'Contents/MacOS' / name
            facts = manifest['bundles'][name]
            if not thin_x86_64(binary, 11):
                raise Failure(f'not an x86_64 kext: {name}')
            if sha256_file(bundle / 'Contents/Info.plist') != facts['plist_sha256']:
                raise Failure(f'{name}: Info.plist differs from the build manifest')
            if info.get('CFBundleIdentifier') != identifier or sha256_file(binary) != facts['executable_sha256']:
                raise Failure(f'{name}: identity or executable differs from the build manifest')
            if 'org.coolstar.VoodooGPIO' in (info.get('OSBundleLibraries') or {}):
                raise Failure(f'{name}: legacy GPIO dependency')
            infos.append(info)
        import runpy
        try:
            runpy.run_path(str(ROOT / 'drivers/TypeCover/build/validation.py'))['validate_versions'](infos)
        except ValueError as e:
            raise Failure(f'typecover versions: {e}')
        return
    config = plistlib.loads((kit / 'config.plist').read_bytes())
    for e in config['Kernel']['Add']:
        plist = base / 'OC/Kexts' / e['BundlePath'] / 'Contents/Info.plist'
        if e.get('Enabled') and plist.is_file():
            info = plistlib.loads(plist.read_bytes())
            if info.get('CFBundleIdentifier') == VOODOOINPUT and info.get('BigSurfOptionalTrackpoint') is True:
                return
    raise Failure('the ESP enables no touch-build VoodooInput (BigSurfOptionalTrackpoint): install lpss first')


def refuse_failed(checks, what):
    """Failure naming every check of CHECKS ({check, pass, details}) that did not pass."""
    failed = [c for c in checks if not c['pass']]
    if failed:
        raise Failure(f'{what}: ' + '; '.join(f'{c["check"]} {json.dumps(c.get("details"), default=str)[:300]}'
                                               for c in failed))


def guard_display_early(comp, build_dir, bundles, kit=None, base=None):
    """The checks of tools/prepare-display-kit.py for a DisplayEarly kit, kept as install checks (#831). Before the
    kit: DK-VALIDATION, DK-BUILD, DK-BUILD-RECORD (the build's tools/test-display.py report passed with no FAIL and
    names this binary; candidate-early/build.json is the `early` variant, candidate only), DK-BUNDLE-FILES,
    DK-BUNDLE-PLIST (Info.plist equal to drivers/Display/early/Info.plist) and DK-MACHO. After, on the ESP pulled
    for the kit (it replaces DK-BASE-INSTALLED: the base is the running ESP, not a deploy record): DK-RESOLUTION
    (the config's UEFI.Output.Resolution is a GOP mode tools/stage-display.py supports, whose RAM block fits the
    GGTT window) and DK-NO-XE / DK-XE-CONTRACT: an enabled BigSurfXe must be the one tools/bigsurf.py install xe put
    on, from a passing build containing prepare-display-kit.py XE_CONTRACT_COMMITS."""
    import runpy
    prep = runpy.run_path(str(TOOLS / 'prepare-display-kit.py'))
    if kit is None:
        early = build_dir / 'candidate-early'
        try:
            report, _ = prep['load_validation'](build_dir)
            info, build_json = prep['load_build'](early)
        except prep['KitError'] as e:
            raise Failure(f'display-early: {e}')
        binary = early / 'BigSurfDisplayEarly.kext/Contents/MacOS/BigSurfDisplayEarly'
        checks = prep['check_inputs'](report, info, build_json, sha256_file(binary) if binary.is_file() else None,
                                      'ram-early')
        checks += prep['check_bundle'](early / 'BigSurfDisplayEarly.kext', 'early')[0]
        refuse_failed(checks, f'{build_dir.relative_to(ROOT)} is no DisplayEarly kit candidate')
        return
    config = plistlib.loads((kit / 'config.plist').read_bytes())
    tool = prep['stage_tool']()
    resolution = prep['firmware_resolution'](config)['value']
    try:
        tool['ggtt_window'](resolution=resolution)
    except tool['StageError'] as e:
        raise Failure(f'DK-RESOLUTION: UEFI.Output.Resolution {resolution!r}: {e}')
    enabled = [e['BundlePath'] for e in config['Kernel']['Add'] if prep['is_xe'](e) and e.get('Enabled')]
    if not enabled:
        return
    xe = read_installs().get('xe', {})
    if enabled != xe.get('bundles'):
        raise Failure(f'DK-XE-CONTRACT: the ESP enables {", ".join(enabled)}, which tools/bigsurf.py install xe did '
                      'not put on: run python3 -I tools/bigsurf.py install xe first')
    try:
        info = json.loads((ROOT / xe['build'] / 'build.json').read_text())
    except (OSError, ValueError) as e:
        raise Failure(f'DK-XE-CONTRACT: the recorded xe build {xe["build"]} has no readable build.json ({e})')
    ok, details = prep['contract_sources'](info.get('input_files') or {}, repo=ROOT)
    if info.get('pass') is not True or not ok:
        raise Failure(f'DK-XE-CONTRACT: the xe build {xe["build"]} did not pass or lacks '
                      f'{" ".join(prep["XE_CONTRACT_COMMITS"])}: {json.dumps(details)[:400]}')


def guard_xe_build(comp, build_dir, bundles, kit=None, base=None):
    """The checks of tools/prepare-xe-kit.py for a BigSurfXe kit, kept as install checks (#831), before the kit:
    XK-BUILD-PASS, XK-BUILD-VERDICTS, XK-BUILD-CANDIDATE, XK-BUILD-PROFILE (the stage profile of kit.xe_profile,
    with uapi for d2 and disp), XK-BUNDLE-FILES, XK-BUNDLE-PLIST (identity, the one IOResources personality, the
    Boot KC libraries, no PCI matching), XK-MACHO and XK-FW-EMBEDDED (build-xe's T-FW audit read every row of the
    profile's firmware lock out of this executable). prepare-kit.py covers the rest: one enabled BigSurfXe, nothing
    changed outside Kernel.Add, ocvalidate."""
    if kit is not None:
        return
    import runpy
    xk = runpy.run_path(str(TOOLS / 'prepare-xe-kit.py'))
    profile = comp.get('kit', {}).get('xe_profile', 'd1')
    try:
        info, _ = xk['load_build'](build_dir)
        rows = xk['read_lock'](xk['FIRMWARE_LOCKS'].get(profile, xk['FIRMWARE_LOCKS']['d1']))
    except xk['KitError'] as e:
        raise Failure(f'xe-build: {e}')
    bundle = build_dir / 'BigSurfXe.kext'
    binary = bundle / 'Contents/MacOS' / xk['EXECUTABLE']
    checks = xk['check_build'](info) + [xk['check_profile'](info, profile)] + xk['check_bundle'](bundle)[0]
    checks.append(xk['check_firmware'](sha256_file(binary) if binary.is_file() else None, rows, None, info))
    refuse_failed(checks, f'{build_dir.relative_to(ROOT)} is no BigSurfXe {profile} kit candidate')


GUARDS = {'touch-production': guard_touch, 'typecover-set': guard_typecover, 'display-early': guard_display_early,
          'xe-build': guard_xe_build}


def install_esp_kext(cid, comp, build_dir, holder, device, surface, stamp, provisioner=None):
    """Pull the running ESP, make a kit that adds this build's bundles to it (tools/prepare-kit.py; providers
    first), install it with tools/surface.py install. The component's kit guards run before and after the kit is
    made. Returns (kit.json, True) after an install, (None, False) when the ESP already enables every bundle with
    this build's content (as the kit writes it)."""
    prepare = load_tool('bigsurf_prepare_kit', 'prepare-kit.py')
    options = comp.get('kit', {})
    bundles = [build_dir / name for name in esp_bundles(comp)]
    for bundle in bundles:
        if not bundle.is_dir():
            raise Failure(f'{build_dir.relative_to(ROOT)} has no {pathlib.PurePosixPath(bundle.relative_to(build_dir))}')
    bundles = link_order(bundles, prepare, options.get('order_after'))
    guards = [GUARDS[g] for g in options.get('guards', ())]
    for guard in guards:
        guard(comp, build_dir, bundles)
    suffix = build_dir.name[len(cid) + 1:]
    pulled = pathlib.Path(device.pull_esp(surface, ROOT / 'private/esp-pulls' / f'install-{cid}-{stamp}'))
    base = pulled / 'EFI'
    config = plistlib.loads((base / 'OC/config.plist').read_bytes())
    present = []
    for bundle in bundles:
        info = bundle_info(bundle)
        name = f'{info["CFBundleExecutable"]}-{suffix}.kext'
        want = bundle_tree(bundle)
        kit_info, rewritten = prepare.kit_info(info, options.get('personality_off', ()), options.get('personality_set'))
        if rewritten:
            want['Contents/Info.plist'] = hashlib.sha256(plistlib.dumps(kit_info)).hexdigest()
        on_esp = base / 'OC/Kexts' / name
        present.append(any(e.get('BundlePath') == name and e.get('Enabled') for e in config['Kernel']['Add']) and
                       on_esp.is_dir() and bundle_tree(on_esp) == want)
    if all(present):
        say('ok', cid, f'the ESP already enables {", ".join(b.name for b in bundles)} with this build\'s content')
        return None, False
    kit = ROOT / 'private/kits' / f'{build_dir.name}-{stamp}'
    try:
        _, meta = prepare.prepare(
            base, bundles, build_dir.name, kit, suffix=suffix, holder=holder, risk='attended',
            description=f'{cid} {build_dir.name}: adds {", ".join(b.name for b in bundles)} to the ESP this machine '
                        f'runs (tools/bigsurf.py install)',
            comment=f'{cid} {suffix} (tools/bigsurf.py install)',
            identifiers=set(options.get('identifiers', ())) or None, libraries=options.get('libraries'),
            forbid_libraries=options.get('forbid_libraries', ()), refuse_boot_args=options.get('refuse_boot_args', ()),
            personality_off=options.get('personality_off', ()), personality_set=options.get('personality_set'),
            order_after=options.get('order_after'), ocvalidate=surface.OCVALIDATE,
            extra={'component': cid, 'build': str(build_dir.relative_to(ROOT)), 'pulled': str(pulled.relative_to(ROOT))})
    except prepare.KitError as e:
        raise Failure(f'kit for {cid}: {e}')
    try:
        for guard in guards:
            guard(comp, build_dir, bundles, kit=kit, base=base)
    except Failure:
        shutil.rmtree(kit, ignore_errors=True)
        raise
    say('ok', 'kit', f'{kit.relative_to(ROOT)}: adds {", ".join(meta["added"])}' +
        (f', disables {", ".join(meta["disabled"])}' if meta['disabled'] else ''))
    if cid == 'sched':
        # Launchd starts the installed daemon before post-boot provisioning. Even a daemon whose policy ABI
        # the new kext rejects consumes this boot's single automatic shadow/enforce attempt.
        provision_install(cid, comp, build_dir, holder, stamp, runner=provisioner, stage_sched=True)
    surface.install(str(kit), holder=holder)
    return meta, True


def esp_part(cid, comp, path, holder, device, surface, stamp, provisioner=None):
    """The esp-kext part of an install (install_esp_kext) and its record in bigsurf-installs.json; True when the ESP
    was written."""
    if not pathlib.Path(surface.OCVALIDATE).is_file():
        raise Failure(f'{pathlib.Path(surface.OCVALIDATE).relative_to(ROOT)} is missing: '
                      'python3 -I tools/bigsurf.py fetch opencore')
    meta, installed = install_esp_kext(cid, comp, path, holder, device, surface, stamp, provisioner)
    if installed:
        probe = surface.boot_probe() or surface.boot_probe(timeout=20)
        state = read_installs()
        state[cid] = {**state.get(cid, {}), 'kit': meta['name'],   # keeps the component's provision record
                      'kit_dir': str((ROOT / 'private/kits' / f'{path.name}-{stamp}').relative_to(ROOT)),
                      'build': str(path.relative_to(ROOT)), 'bundles': meta['added'],
                      'loaded': meta['loaded'],
                      'boot': probe[0] if probe else None, 'installed': stamp}
        write_installs(state)
    return installed


def install(cid, holder, device=None, surface=None, build_dir=None, now=None, provisioner=None, tool_runner=None):
    """Install one built component the ways config/components.json names. Ends with exit 3 ("owner: reboot") on the
    device when an ESP kext went on; off the device it names the reboot command and also returns 3."""
    device = device or Device()
    surface = surface or load_surface()
    comps = components()['components']
    if cid not in comps:
        raise Failure(f'no component {cid!r}; config/components.json has {", ".join(comps)}')
    comp = comps[cid]
    if comp.get('blocked'):
        raise Failure(f'{cid} is blocked: {comp["blocked"]}')
    kinds = comp.get('install') or {}
    if not kinds:
        raise Failure(f'{cid} has no install kind in config/components.json')
    on_device = surface.on_device()
    path, record = find_build(comp.get('build_of', cid), on_device, build_dir, comp.get('variants', ()))
    stamp = base = (now or datetime.datetime.now)().strftime('%Y%m%d-%H%M%S')
    n = 1
    pulls = ROOT / 'private/esp-pulls'
    while (pulls / f'install-{cid}-{stamp}').exists() or (pulls / f'install-{cid}-{stamp}-route').exists():
        n += 1   # a second install in the same second
        stamp = f'{base}-{n}'
    esp_disabled = False
    if comp.get('install_by_library'):
        comp, esp_disabled = install_route(cid, comp, path, device, surface, stamp, holder)
        kinds = comp['install']
    if 'auxkc' in kinds:
        return install_sequence(cid, comp, path, holder, device, surface, stamp, on_device, runner=tool_runner,
                                esp_disabled=esp_disabled)
    rebooting = False
    if 'esp-kext' in kinds:
        rebooting = esp_part(cid, comp, path, holder, device, surface, stamp, provisioner) and bool(comp.get('reboots'))
    if 'provision' in kinds:
        if rebooting:   # Verify the jobs against the kext from the new ESP kit after reboot.
            print(f'after the reboot: python3 -I tools/bigsurf.py install {cid} --lease-holder {holder} '
                  f'(provision.py checks and applies {", ".join(provision_entries(comp))})')
        else:
            rc = provision_install(cid, comp, path / comp.get('provision_dir', ''), holder, stamp, runner=provisioner)
            if rc == OWNER_REBOOT:
                return OWNER_REBOOT
    if not rebooting:
        print(f'installed {cid}')
        return 0
    if on_device:
        surface.request_reboot()   # records the pending reboot and exits 3 with "owner: reboot"
        return OWNER_REBOOT
    print(f'reboot needed: python3 -I tools/surface.py reboot, then python3 -I tools/bigsurf.py status')
    return OWNER_REBOOT


# -- One bundle, two routes (Audio A4 #857)
#
# org.bigsurf.Audio builds as an esp variant (Boot KC libraries only: OpenCore injects it) or an auxkc variant (it also
# links IOAudioFamily, which is not in the Boot KC: it lives in the AuxKC, stage-auxkc.py profile audio). The
# component's install_by_library names the library and the bundle; the build's Info.plist picks the route: linked,
# the AuxKC part only (install_sequence); not linked, the esp-kext part only. A bundle identifier must never be in
# both places (the second copy cannot load). The AuxKC route therefore starts, when the running ESP enables an entry of
# the kit's identifiers (an A2/A3/A5 esp build), with a disable-only kit (prepare-kit.py disable=...; surface.py
# install rotates the fallbacks as for any kit) and an owner reboot before anything goes into the AuxKC: kmutil must
# not build the AuxKC copy while the Boot KC still carries the bundle. The rerun after that boot finds no enabled
# entry and goes on. The ESP route refuses
# while bigsurf-installs.json records the AuxKC part; stage-auxkc.py uninstall removes that.

def disable_esp_entries(cid, comp, identifiers, pulled, holder, surface, stamp):
    """A disable-only kit over the PULLED ESP for IDENTIFIERS, installed with tools/surface.py install (fallback
    rotation included); the component's ESP record is dropped. Returns the kit's kit.json."""
    if not pathlib.Path(surface.OCVALIDATE).is_file():
        raise Failure(f'{pathlib.Path(surface.OCVALIDATE).relative_to(ROOT)} is missing: '
                      'python3 -I tools/bigsurf.py fetch opencore')
    prepare = load_tool('bigsurf_prepare_kit', 'prepare-kit.py')
    name = f'{cid}-esp-off-{stamp}'
    kit = ROOT / 'private/kits' / name
    try:
        _, meta = prepare.prepare(
            pulled / 'EFI', [], name, kit, holder=holder, risk='attended', disable=sorted(identifiers),
            description=f'{cid}: disables the ESP copy of {", ".join(sorted(identifiers))} before its Auxiliary KC '
                        'build is installed (tools/bigsurf.py install)',
            ocvalidate=surface.OCVALIDATE,
            extra={'component': cid, 'pulled': str(pulled.relative_to(ROOT))})
    except prepare.KitError as e:
        raise Failure(f'disable-only kit for {cid}: {e}')
    say('ok', 'kit', f'{kit.relative_to(ROOT)}: disables {", ".join(meta["disabled"])}')
    surface.install(str(kit), holder=holder)
    state = read_installs()
    if cid in state:
        for key in ('bundles', 'kit_dir', 'kit'):
            state[cid].pop(key, None)
        state[cid]['esp_disabled'] = {'kit': str(kit.relative_to(ROOT)), 'entries': meta['disabled'],
                                      'installed': stamp}
        write_installs(state)
    return meta


def install_route(cid, comp, build_dir, device, surface, stamp, holder=None):
    """(COMP with only the install kind its build's Info.plist selects, True when this run disabled the ESP copy and
    the AuxKC part must wait for the next boot) (see the section comment)."""
    rule = comp['install_by_library']
    info = bundle_info(build_dir / rule['bundle'])
    links = rule['library'] in (info.get('OSBundleLibraries') or {})
    kinds = dict(comp['install'])
    rec = read_installs().get(cid, {})
    if links:
        kinds = {'auxkc': kinds['auxkc']}
        identifiers = set(comp.get('kit', {}).get('identifiers', ())) or {info['CFBundleIdentifier']}
        pulled = pathlib.Path(device.pull_esp(surface, ROOT / 'private/esp-pulls' / f'install-{cid}-{stamp}-route'))
        base = pulled / 'EFI/OC'
        config = plistlib.loads((base / 'config.plist').read_bytes())
        enabled = []
        for e in config['Kernel']['Add']:
            plist = base / 'Kexts' / e['BundlePath'] / e.get('PlistPath', 'Contents/Info.plist')
            if e.get('Enabled') and plist.is_file() and \
                    plistlib.loads(plist.read_bytes()).get('CFBundleIdentifier') in identifiers:
                enabled.append(e['BundlePath'])
        if enabled:
            if not holder:
                raise Failure(f'the ESP enables {", ".join(enabled)} with the bundle identifier of '
                              f'{build_dir.relative_to(ROOT)}; disabling it needs the lease holder')
            disable_esp_entries(cid, comp, identifiers, pulled, holder, surface, stamp)
            return {**comp, 'install': kinds}, True
        if rec.get('bundles'):   # the ESP copy is gone: the record now describes the AuxKC part alone
            state = read_installs()
            for key in ('bundles', 'kit_dir', 'kit'):
                state[cid].pop(key, None)
            write_installs(state)
    else:
        kinds.pop('auxkc', None)
        if rec.get('auxkc'):
            parts = ', '.join(f'{p} (kit {r["kit"]})' for p, r in sorted(rec['auxkc'].items()))
            raise Failure(f'the Auxiliary KC holds {cid} ({parts}); {build_dir.relative_to(ROOT)} does not link '
                          f'{rule["library"]} and goes on the ESP: run tools/stage-auxkc.py --profile '
                          f'{next(iter(sorted(rec["auxkc"])))} uninstall KIT first')
    return {**comp, 'install': kinds}, False


# -- AuxKC kexts (Repo R5 #831)
#
# org.bigsurf.Display, org.bigsurf.Accel and the auxkc build of org.bigsurf.Audio live in the Auxiliary Kernel
# Collection: tools/stage-auxkc.py prepare makes the kit from the build (host only), install puts it in
# /Library/Extensions and rebuilds the AuxKC with kmutil load --no-authorization (no approval click). The install
# runs in the everyday boot, while the previous build of the same kext is loaded and in use: the kernel keeps a
# loaded kext, so the new build only waits in the collection (tools/stage-auxkc.py's header has the kmutil and XNU
# facts). The boot-args are not touched. Each run is one resumable step that exits 3 ("owner: reboot"):
#   esp-off   (audio moving from the ESP) the ESP copy is disabled; the AuxKC part waits for the boot without it;
#   everyday  the component's ESP part (DisplayEarly) is written and every AuxKC part is in the collection; the next
#             boot loads them.
# The rerun after that boot finds the loaded UUIDs are the build's and exits 0; status shows them.
# private/bigsurf-boot-sequence.json holds the step of each component between its install and that boot.

BOOT_SEQUENCE = 'private/bigsurf-boot-sequence.json'
BOOT_ARGS_COMMAND = "sysctl -n kern.bootargs; printf '\\001\\n'; nvram boot-args 2>/dev/null || true"
# stage-auxkc.py profile -> (its prepare argument naming the build, the bundle identifier)
AUXKC = {'display': ('--validation', 'org.bigsurf.Display'), 'accel': ('--build', 'org.bigsurf.Accel'),
         'audio': ('--build', 'org.bigsurf.Audio')}
AUXKC_EXIT = {1: 'failed (the record holds kmutil\'s output)', 2: 'refused the kit or its arguments',
              3: 'refused by a guard (AUX-*)', 4: 'kmutil load --no-authorization still asked for an approval'}


def read_sequence():
    try:
        return json.loads((ROOT / BOOT_SEQUENCE).read_text())
    except (OSError, ValueError):
        return {}


def write_sequence(seq):
    path = ROOT / BOOT_SEQUENCE
    if not seq.get('components'):
        path.unlink(missing_ok=True)
        return
    path.parent.mkdir(parents=True, exist_ok=True)
    tmp = path.with_suffix('.tmp')
    tmp.write_text(json.dumps(seq, indent=2, sort_keys=True) + '\n')
    tmp.replace(path)


def boot_args_now(surface):
    """(running kern.bootargs, NVRAM boot-args) of the machine, the values compared as token lists."""
    text = surface.ssh(BOOT_ARGS_COMMAND).decode(errors='replace')
    running, _, nvram = text.partition('\x01')
    nvram = nvram.strip()
    if nvram.startswith('boot-args'):
        nvram = nvram[len('boot-args'):].strip()
    return ' '.join(running.split()), ' '.join(nvram.split())


def run_tool(argv):
    """tools/<argv[0]> with the rest of ARGV under python3 -I, its output streamed; returns its exit code."""
    return subprocess.run([sys.executable, '-I', str(TOOLS / argv[0]), *map(str, argv[1:])], cwd=ROOT).returncode


def auxkc_parts(comp):
    """{stage-auxkc.py profile: the build's bundle} of a component."""
    return dict(comp.get('install', {}).get('auxkc') or {})


def kext_uuid(bundle):
    info = bundle_info(bundle)
    return load_surface().macho_uuid((pathlib.Path(bundle) / 'Contents/MacOS' / info['CFBundleExecutable']).read_bytes())


def install_auxkc(cid, profile, build_dir, holder, stamp, runner):
    """stage-auxkc.py prepare (host only) and install --no-authorization of one AuxKC part; returns its record."""
    flag, bundle_id = AUXKC[profile]
    kit, n = ROOT / 'private/kits' / f'{build_dir.name}-{profile}-{stamp}', 1
    while kit.exists() or kit.with_name(kit.name + '-install').exists():   # a retry in the same second
        n += 1
        kit = ROOT / 'private/kits' / f'{build_dir.name}-{profile}-{stamp}-{n}'
    rc = runner(['stage-auxkc.py', '--profile', profile, 'prepare', flag, build_dir, '--output', kit, '--name', kit.name])
    if rc:
        raise Failure(f'stage-auxkc.py prepare refused {build_dir.relative_to(ROOT)} for {profile} (exit {rc}; '
                      'its reason is above)')
    evidence = kit.with_name(kit.name + '-install')
    rc = runner(['stage-auxkc.py', '--profile', profile, '--lease-holder', holder, 'install', kit, '--output', evidence,
                 '--no-authorization'])
    if rc:
        raise Failure(f'stage-auxkc.py install ({profile}) exited {rc}: {AUXKC_EXIT.get(rc, "failed")}; evidence '
                      f'{evidence.relative_to(ROOT)}/summary.txt')
    say('ok', cid, f'{bundle_id} is in the Auxiliary KC from {kit.relative_to(ROOT)} (evidence '
                   f'{evidence.relative_to(ROOT)})')
    return {'kit': str(kit.relative_to(ROOT)), 'evidence': str(evidence.relative_to(ROOT)), 'installed': stamp}


def owner_reboot(surface, on_device, then):
    print(f'after the reboot: {then}')
    if on_device:
        surface.request_reboot()   # records the pending reboot and exits 3 with "owner: reboot"
        return OWNER_REBOOT
    print('reboot needed: python3 -I tools/surface.py reboot, then the command above')
    return OWNER_REBOOT


def end_inert_request(seq, cid, holder, surface):
    """Settle a request an earlier tools/bigsurf.py left in the sequence file, before the install of CID. That version
    installed AuxKC kexts in a boot whose boot-args left out the tokens that arm them (bigsurf-display,
    bigsurf-accel-boot, bigsurf-present): it recorded components at step `inert` and the NVRAM value it replaced
    (`everyday`). While NVRAM is still such a value the next boot has BigSurfXe armed with its first stage never
    started (tools/surface.py leaves_xe_unstarted), so the install is refused, the record stays and the Failure
    carries the command that writes the recorded value back. This function writes no boot-args: the holder of the
    lease runs that command. Once NVRAM starts the stage again the record is dropped: CID installs in this run, and
    every other component of the record is named with its install command. Without such a record this does nothing."""
    entries = seq['components']
    waiting = [c for c, e in entries.items() if e['step'] == 'inert']
    if waiting:
        nvram = boot_args_now(surface)[1]
        if surface.leaves_xe_unstarted(nvram):
            everyday = seq.get('everyday')
            raise Failure(f'{", ".join(waiting)} waited for an install in a boot without the display tokens, and NVRAM '
                          'boot-args still leave BigSurfXe unstarted (bigsurfxe=1 without bigsurf-accel-boot=1 and '
                          'bigsurf-display=2). Restore the everyday value, then '
                          'rerun: python3 -I tools/surface.py boot-args --exact '
                          + (shlex.quote(everyday) if everyday else '<the everyday boot-args>'))
        for c in waiting:
            del entries[c]
            if c != cid:
                say('pending', c, 'its install has not run: '
                                  f'python3 -I tools/bigsurf.py install {c} --lease-holder {holder}')
    seq.pop('inert', None)
    seq.pop('everyday', None)
    if waiting:
        write_sequence(seq)


def install_sequence(cid, comp, build_dir, holder, device, surface, stamp, on_device, runner=None, esp_disabled=False):
    """An install with AuxKC parts (see the section comment): one resumable step per run. ESP_DISABLED: this run
    disabled the ESP copy of the bundle (install_route), so nothing goes into the AuxKC before the next boot."""
    runner = runner or run_tool
    rerun = f'python3 -I tools/bigsurf.py install {cid} --lease-holder {holder}'
    probe = surface.boot_probe() or surface.boot_probe(timeout=20)
    if not probe:
        raise Failure('the boot session (kern.bootsessionuuid) cannot be read over ssh')
    boot, build = probe[0], str(build_dir.relative_to(ROOT))
    seq = read_sequence()
    entries = seq.setdefault('components', {})
    end_inert_request(seq, cid, holder, surface)
    finished = {c for c, e in entries.items() if e['step'] == 'everyday' and e['boot'] != boot}
    for c in finished:   # the boot after their install came: nothing of the sequence is left for them
        del entries[c]
    mine = entries.get(cid)
    parts = auxkc_parts(comp)
    if mine and mine['boot'] == boot and (mine['build'] == build or mine['step'] == 'esp-off'):
        say('pending', cid, 'the ESP copy is disabled from the next boot; owner: reboot' if mine['step'] == 'esp-off'
            else f'{build} is installed and loads at the next boot; owner: reboot')
        return owner_reboot(surface, on_device, rerun)
    if esp_disabled:
        # this boot still runs the ESP copy: the AuxKC part waits for the next boot, and a rerun in this one waits too
        entries[cid] = {'step': 'esp-off', 'boot': boot, 'build': build}
        write_sequence(seq)
        say('ok', cid, 'the ESP copy is disabled from the next boot; the Auxiliary KC install continues in it')
        return owner_reboot(surface, on_device, rerun)
    listing = surface.ssh('kmutil showloaded --list-only 2>/dev/null; true').decode(errors='replace')
    uuids = {p: kext_uuid(build_dir / bundle) for p, bundle in parts.items()}
    aux_left = [p for p in parts if uuids[p].upper() not in loaded_line(listing, AUXKC[p][1]).upper()]
    rec = read_installs().get(cid, {})
    esp_left = bool(esp_bundles(comp)) and not (rec.get('build') == build and all(
        rec.get('loaded', {}).get(bundle_info(build_dir / b)['CFBundleIdentifier'], '').upper()
        in listing.upper() for b in esp_bundles(comp)))
    if not aux_left and not esp_left:
        write_sequence(seq)
        say('ok', cid, f'this machine runs {build} ({", ".join(sorted(parts))} from the Auxiliary KC)')
        print(f'installed {cid}')
        return 0
    if cid in finished:
        write_sequence(seq)
        raise Failure(f'the boot after installing {build} does not run it '
                      f'({", ".join(aux_left + (["the ESP part"] if esp_left else []))}): see python3 -I tools/bigsurf.py '
                      f'status; a rerun starts the install over')
    if esp_left:
        esp_part(cid, comp, build_dir, holder, device, surface, stamp)
    state = read_installs()
    record = state.setdefault(cid, {})
    for profile in aux_left:
        record.setdefault('auxkc', {})[profile] = dict(install_auxkc(cid, profile, build_dir, holder, stamp, runner),
                                                      build=build)
        record.setdefault('loaded', {})[AUXKC[profile][1]] = uuids[profile]
    record.update(build=build, boot=boot, kit=record.get('kit') or f'{build_dir.name} (Auxiliary KC)')
    write_installs(state)
    entries[cid] = {'step': 'everyday', 'boot': boot, 'build': build}
    write_sequence(seq)
    return owner_reboot(surface, on_device, f'python3 -I tools/bigsurf.py status (or {rerun}, which then exits 0)')


PROVISION_MANIFEST = 'private/platform/provision-manifest.local.json'   # tools/provision.py LOCAL_MANIFEST
# A provision install names template components; each takes its build through this provision.rebuild_manifest argument.
PROVISION_BUILDS = {'heartbeat': 'heartbeat', 'field': 'field', 'ace': 'ace', 'chrome-gpu-launcher': 'chrome_launcher',
                    'sched': 'sched',
                    'touch-keyboard': 'touch', 'pen-session': 'touch', 'touch-receiver': 'touch', 'contact-probe': 'touch'}


def provision_entries(comp):
    names = comp.get('install', {}).get('provision', [])
    return [names] if isinstance(names, str) else list(names)


def local_manifest(cid, comp, build_dir, holder, stamp, provision):
    """Write PROVISION_MANIFEST from config/provision-manifest.template.json: this build for comp's provision
    entries, the newest recorded build for the entries other components installed (bigsurf-installs.json), the
    template's static components, and lease holder `holder` with no release step (the caller keeps its lease).
    Returns {entry: build}."""
    builds = {}
    for other, rec in sorted(read_installs().items(), key=lambda kv: kv[1].get('provisioned', '')):
        if other != cid:
            builds.update({entry: rec['provision_build'] for entry in rec.get('provision', [])})
    builds.update({entry: str(build_dir.relative_to(ROOT)) for entry in provision_entries(comp)})
    unknown = sorted(set(builds) - set(PROVISION_BUILDS))
    if unknown:
        raise Failure(f'{cid}: no provision generator for {", ".join(unknown)}')
    gone = [f'{entry} ({b})' for entry, b in sorted(builds.items()) if not (ROOT / b).is_dir()]
    if gone:
        raise Failure(f'recorded builds are gone: {", ".join(gone)}; rebuild and reinstall those components')
    out = ROOT / PROVISION_MANIFEST
    out.parent.mkdir(parents=True, exist_ok=True)
    try:
        manifest = provision.rebuild_manifest(
            provision.TEMPLATE, f'local-{stamp}', root=ROOT, holder=holder,
            command=f'python3 -I tools/bigsurf.py install {cid} --lease-holder {holder}',
            **{PROVISION_BUILDS[entry]: b for entry, b in builds.items()})
        if out.exists():   # derived from the template and the install records every time: no backup
            out.unlink()
        provision.write_manifest(manifest, out, ROOT)
    except (provision.ProvisionError, OSError, ValueError, KeyError) as e:
        raise Failure(f'provision manifest for {cid}: {e}')
    return builds


def run_provision(argv):
    """tools/provision.py with argv, its output streamed; returns its exit code."""
    return subprocess.run([sys.executable, '-I', str(TOOLS / 'provision.py'), *argv], cwd=ROOT).returncode


def provision_install(cid, comp, build_dir, holder, stamp, runner=None, provision=None, stage_sched=False):
    """Install comp's provision entries with tools/provision.py from a manifest generated for this build (see
    local_manifest) against the host in private/surface-access.json (localhost on the device). Returns 0, or
    OWNER_REBOOT when provision.py exits 3 (its run resumes after the reboot); any other exit is a Failure.
    stage_sched copies the matching scheduler files for launchd before the ESP update. Only the live
    provisioning pass records the build as provisioned."""
    provision = provision or load_tool('bigsurf_provision', 'provision.py')
    access = read_access(ROOT / 'private/surface-access.json')
    if not access or not access.get('host'):
        raise Failure('private/surface-access.json names no host: python3 -I tools/bigsurf.py bootstrap')
    builds = local_manifest(cid, comp, build_dir, holder, stamp, provision)
    say('ok', 'manifest', f'{PROVISION_MANIFEST}: ' + ', '.join(f'{e} from {b}' for e, b in sorted(builds.items())))
    argv = ['--manifest', str(ROOT / PROVISION_MANIFEST), '--host', access['host']]
    if stage_sched:
        rc = (runner or run_provision)([*argv, '--stage-sched'])
        if rc:
            raise Failure(f'staging scheduler files for the next boot exited {rc}')
        return 0
    rc = (runner or run_provision)(argv)
    if rc not in (0, OWNER_REBOOT):
        raise Failure(f'tools/provision.py exited {rc} (its output is above; a rerun resumes at the failed step)')
    state = read_installs()
    state[cid] = dict(state.get(cid, {}), provision=provision_entries(comp),
                      provision_build=str(build_dir.relative_to(ROOT)), manifest=PROVISION_MANIFEST, provisioned=stamp)
    write_installs(state)
    if rc == OWNER_REBOOT:
        print(f'owner: reboot, then rerun python3 -I tools/bigsurf.py install {cid} --lease-holder {holder}')
    return rc


def loaded_line(listing, bundle_id):
    return next((l for l in listing.splitlines() if f' {bundle_id} (' in f' {l.strip()}'), '')


def status(surface=None):
    """Each component bigsurf.py installed on the ESP: its kexts' loaded UUIDs against the kit's "loaded". Exit 0
    when every one matches, 3 when an install waits for the owner's reboot, 1 on a mismatch."""
    surface = surface or load_surface()
    state, waiting = read_installs(), read_sequence().get('components', {})
    if not state and not waiting:
        print('nothing installed with tools/bigsurf.py install')
        return 0
    probe = surface.boot_probe() or surface.boot_probe(timeout=20)
    if not probe:
        raise Failure('the boot session (kern.bootsessionuuid) cannot be read over ssh')
    listing = surface.ssh('kmutil showloaded --list-only 2>/dev/null; true').decode(errors='replace')
    bad = pending = 0
    for cid, entry in sorted(waiting.items()):
        if entry['step'] == 'inert':   # the request end_inert_request closes at the component's next install
            say('pending', cid, 'its install has not run: '
                                f'python3 -I tools/bigsurf.py install {cid} --lease-holder <lane>')
            pending += 1
    for cid, rec in sorted(state.items()):
        if waiting.get(cid, {}).get('step') == 'inert':
            continue
        for bid, want in sorted(rec.get('loaded', {}).items()):
            line = loaded_line(listing, bid)
            if want.upper() in line.upper():
                say('ok', cid, f'{bid} loaded with UUID {want} (kit {rec["kit"]})')
            elif rec.get('boot') == probe[0]:
                say('pending', cid, f'{rec["kit"]} was installed in this boot; owner: reboot')
                pending += 1
            else:
                say('MISMATCH', cid, f'{bid} is {line.strip()[-80:] or "not loaded"}; kit {rec["kit"]} wants {want}')
                bad += 1
    if 'sched' in state:
        guard = surface.ssh(f'sysctl -n {SCHED_GUARD_SYSCTL} 2>/dev/null; true').decode(errors='replace').strip()
        if guard:   # loaded (the loop above reports a kext that is not)
            ok, words = sched_guard_reading(guard)
            say('ok' if ok else 'PROBLEM', 'sched guard', words)
            bad += not ok
    return 1 if bad else OWNER_REBOOT if pending else 0


SCHED_GUARD_SYSCTL = 'kern.bigsurf_sched.guard'


def sched_guard_reading(text):
    """(ok, words) for kern.bigsurf_sched.guard: tools/provision.py sched_guard_reading (#894)."""
    return load_tool('bigsurf_provision', 'provision.py').sched_guard_reading(text)


def main(argv=None):
    parser = argparse.ArgumentParser(prog='bigsurf.py', description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = parser.add_subparsers(dest='command', required=True)
    sub.add_parser('bootstrap', help='once, on the Surface: access file, loopback, helper, base kit, identity')
    sub.add_parser('doctor', help='what this machine has and lacks; writes nothing')
    f = sub.add_parser('fetch', help='place the pinned inputs of components (default: all of them) or lock ids')
    f.add_argument('ids', nargs='*', help='component ids or config/inputs.lock ids')
    f.add_argument('--all', action='store_true', help='every row of config/inputs.lock')
    f.add_argument('--cache', action='append', default=[], type=pathlib.Path,
                   help='directory to take files from before any download (repeatable)')
    f.add_argument('--no-network', action='store_true', help='refuse any download')
    b = sub.add_parser('build', help='build one component of config/components.json')
    b.add_argument('component')
    b.add_argument('--developer-dir', help='developer directory for the build (default: xcode-select -p)')
    i = sub.add_parser('install', help='install one built component (exit 3: the owner reboots)')
    i.add_argument('component')
    i.add_argument('--lease-holder', required=True, help='the lane holding the Surface lease (surface.py lease take)')
    i.add_argument('--build', help='build directory to install (default: this commit\'s build by this machine)')
    sub.add_parser('status', help='loaded UUIDs of what bigsurf.py installed, against its kits')
    sub.add_parser('field', help='field reports (#871): mark, list, packet, file, sync, pull, export, mem, uninstall (tools/field.py)')
    sub.add_parser('prune-local', help='list (or with --apply delete) old build/ directories (tools/prune-build.py)')
    argv = sys.argv[1:] if argv is None else list(argv)
    if argv[:1] == ['field']:   # tools/field.py parses its own arguments
        return load_tool('bigsurf_field', 'field.py').main(argv[1:])
    if argv[:1] == ['prune-local']:   # tools/prune-build.py parses its own arguments
        return load_tool('bigsurf_prune_build', 'prune-build.py').main(argv[1:])
    args = parser.parse_args(argv)
    try:
        if args.command == 'bootstrap':
            return bootstrap()
        if args.command == 'fetch':
            return fetch(args.ids, args.cache, network=not args.no_network, every=args.all)
        if args.command == 'build':
            return build(args.component, args.developer_dir)
        if args.command == 'install':
            return install(args.component, args.lease_holder, build_dir=args.build)
        if args.command == 'status':
            return status()
        return doctor()
    except Failure as e:
        print(f'bigsurf: {e}', file=sys.stderr)
        return 1


if __name__ == '__main__':
    raise SystemExit(main())
