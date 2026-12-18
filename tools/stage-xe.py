#!/usr/bin/env python3
"""Install the BigSurfXe kit on the Surface and drive the debug.bigsurfxe_* sysctls (D1, D2). Run with python3 -I.

Library half (loaded by tools/test-gpu-xe.py `remote` with runpy) and CLI half:

  install KIT [--reboot] [--force-base]  install a prepare-xe-kit.py output (its kit/) through tools/surface.py
  uninstall KIT [--reboot]               install its uninstall-kit/ (the base config, holder D) the same way
  boot-args [--disarm | --ram-scanout --tlbto keep|drop]
                                         print the boot-args diff the owner must apply; never writes NVRAM
                                         (--ram-scanout: #102 combined boot with DisplayEarly's RAM scanout;
                                         profile disp makes xe display the default)
  status                                 the debug.bigsurfxe_* read-only sysctls and results as JSON
  stage N|abort | rc6 | wdog S | env STR | clear-guard | clear-power-guard | scan-full 0|1 | uapi 0|1
                                         one sysctl write (root through sudo); no run-condition prechecks:
                                         stage and window runs belong to `test-gpu-xe.py remote`
  push-userland KIT [--dry-run] [--lease-holder L]  copy a userspace/BigSurfXe/bundle/build.py kit (D2) to
                                         ~/bigsurf-xe/<kit id>/ over ssh and verify every file's SHA-256

Writes go through `sudo -S` with the stored password from private/surface-access.json (`--sudo password`,
the default) or, if the installed helper supports `xe-stage`, through `sudo -n /usr/local/libexec/bigsurf-esp
xe-stage ...` (`--sudo helper`). This tool never changes boot-args and changes the
ESP only through tools/surface.py, which records every install under private/deploys/.

With profile d2, `uapi 1|0` opens and closes the userspace window (sub-stage U; the
helper has no verb for it, so only --sudo password); read_results accepts the 36-byte int32[9] of profile d2;
read_uapi_stats returns debug.bigsurfxe_uapi_stats. push-userland writes only below the ssh user's
~/bigsurf-xe/ (no sudo, no system directory, no /Library/GPUBundles, never the ESP) while lane D holds the
lease, refuses a kit id already
present with different contents, and installs nothing: the harness runs the tools from there.
"""
import argparse
import hashlib
import json
from pathlib import Path
import plistlib
import re
import io
import shlex
import struct
import subprocess
import sys
import tarfile
import runpy
import time

ROOT = Path(__file__).resolve().parents[1]
ACCESS = ROOT / 'private/surface-access.json'
TRANSPORTS = None   # tools/surface_transport.py, loaded on first use
SURFACE = ROOT / 'tools/surface.py'
HELPER = '/usr/local/libexec/bigsurf-esp'  # tools/surface.py HELPER
MOUNT = '/Volumes/BIGSURF-ESP'              # tools/surface-esp-helper.sh MOUNT
LEASE = '/Users/Shared/bigsurf-lease.json'  # tools/surface.py LEASE
SYSCTL = '/usr/sbin/sysctl'
OID_PREFIX = 'debug.bigsurfxe_'
KIT_KEXT_RE = re.compile(r'BigSurfXe-[0-9]{3}\.kext\Z')
ABORT = 99

# ServiceSysctl.cpp registers uapi only with BSXE_UAPI. READ_COMMAND still emits
# an absent marker for it so every profile supplies the same set of keys.
READ_OIDS = ('state', 'stage', 'running', 'progress', 'summary', 'wdog', 'env', 'uapi')
# ServiceEnv.cpp: space-separated k=v pairs over [A-Za-z0-9_.,:/=+-], e.g. `xe.pg=0 xe.engines=rcs0,bcs0`.
ENV_RE = re.compile(r'[A-Za-z0-9_.,:/=+-]+(?: [A-Za-z0-9_.,:/=+-]+)*\Z')
# Arming Xe alone removes competing display and GPU test arguments as well as -v.
CONFLICTING_PREFIXES = ('bigsurf-display', 'bigsurf-ram', 'bigsurf-gpu-test', 'bigsurf-ggtt-')
# For RAM scanout, keep DisplayEarly's staged RAM mode and GGTT window.
# The bigsurf-ram-xe=1 token marks the shared boot for both drivers (#102).
RAM_SCANOUT_PREFIXES = ('bigsurf-ram', 'bigsurf-ggtt-')
RAM_ARM, XE_CONTRACT = 'bigsurf-ram=3', 'bigsurf-ram-xe=1'
# RAM scanout also permits BigSurfFramebuffer to adopt the early buffer (#44).
# The adopting framebuffer leaves GFX0 available to Xe (bsxe::framebufferOwnsGfx0).
FB_ADOPT_ARG = 'bigsurf-display=2'
GGTT_WINDOW_ARGS = ('bigsurf-ggtt-start', 'bigsurf-ggtt-bytes')
TLBTO_CHOICES = ('keep', 'drop')

class StageError(RuntimeError):
    """A refused argument, a failed remote command or a kit that does not verify."""


# ---------------------------------------------------------------------------
# Transport

class Result:
    def __init__(self, returncode, stdout=b'', stderr=b'', seconds=0.0):
        self.returncode, self.stdout, self.stderr, self.seconds = returncode, stdout, stderr, seconds


def transports():
    global TRANSPORTS
    if TRANSPORTS is None:
        TRANSPORTS = runpy.run_path(str(Path(__file__).with_name('surface_transport.py')))
    return TRANSPORTS


class SshTransport:
    """The Surface through tools/surface_transport.py (ssh -o BatchMode=yes to HOST, or the local transport on the
    device), as tools/surface.py ssh(). `log(record)` receives every command."""

    def __init__(self, host, sudo_password=None, log=None, connect_timeout=10, via=None):
        if not host or host.startswith('-'):
            raise StageError(f'bad ssh host {host!r}')
        self.host = host
        self.sudo_password = sudo_password
        self.log = log
        self.connect_timeout = connect_timeout
        self.via = via or transports()['Ssh'](host, connect_timeout)

    def run(self, command, data=None, timeout=300, secret=False):
        started = time.monotonic()
        try:
            done = self.via.run(command, data, timeout)
            result = Result(done.returncode, done.stdout, done.stderr)
        except subprocess.TimeoutExpired as error:
            result = Result(None, error.stdout or b'', (error.stderr or b'') + b'\n[timeout]\n')
        result.seconds = round(time.monotonic() - started, 3)
        if self.log:
            self.log({'command': command, 'stdin': '<sudo password>' if secret else
                      (f'<{len(data)} bytes>' if data else None), 'exit': result.returncode,
                      'seconds': result.seconds, 'stdout_bytes': len(result.stdout),
                      'stderr': result.stderr.decode(errors='replace')[-400:]})
        return result


def load_access(path=ACCESS):
    path = Path(path)
    return json.loads(path.read_text()) if path.is_file() else None


def default_host(access):
    if not access:
        raise StageError(f'no --host and no {ACCESS.relative_to(ROOT)} (host, user, sudo_password)')
    return f"{access['user']}@{access['host']}"


def make_transport(host=None, access_path=ACCESS, log=None):
    access = load_access(access_path)
    lib = transports()
    try:
        via = lib['transport'](access, host)
    except lib['TransportError'] as e:
        raise StageError(str(e))
    return SshTransport(host or default_host(access), (access or {}).get('sudo_password'), log, via=via)


# ---------------------------------------------------------------------------
# Sysctl writes

def _int_arg(value, name):
    if isinstance(value, bool):
        raise StageError(f'{name}: {value!r} is not an integer')
    try:
        return int(str(value), 10)
    except ValueError:
        raise StageError(f'{name}: {value!r} is not an integer') from None


def check_write(name, value):
    """Validate one write; returns (oid suffix, value text, helper verb argv)."""
    if name == 'stage':
        if str(value) == 'abort':
            value = ABORT
        v = _int_arg(value, 'stage')
        if not (1 <= v <= 6 or v == ABORT):
            raise StageError(f'stage {v}: write 1..6 or 99 (abort)')
        return 'stage', str(v), ['xe-stage', str(v)]
    if name == 'rc6':
        if _int_arg(value, 'rc6') != 1:
            raise StageError('rc6: only 1 is a request')
        return 'rc6', '1', ['xe-stage', 'rc6']
    if name == 'wdog':
        v = _int_arg(value, 'wdog')
        if v != 0 and not 5 <= v <= 600:
            raise StageError(f'wdog {v}: 0 (per-stage default) or 5..600 seconds')
        return 'wdog', str(v), ['xe-stage', 'wdog', str(v)]
    if name == 'env':
        if not isinstance(value, str) or len(value) > 511 or (value and not ENV_RE.match(value)) or \
                any('=' not in pair for pair in value.split()):
            raise StageError('env: space-separated k=v pairs over [A-Za-z0-9_.,:/=+-], at most 511 bytes')
        return 'env', value, ['xe-stage', 'env', value]
    if name == 'clear_guard':
        if _int_arg(value, 'clear_guard') != 1:
            raise StageError('clear_guard: only 1 clears the guard')
        return 'clear_guard', '1', ['xe-stage', 'clear-guard']
    if name == 'gpu_power_clear_guard':
        if _int_arg(value, 'gpu_power_clear_guard') != 1:
            raise StageError('gpu_power_clear_guard: only 1 deletes bigsurf-gpu-power-guard')
        # #109 D5; the bigsurf-esp helper has no verb for it: None makes --sudo helper refuse
        return 'gpu_power_clear_guard', '1', None
    if name == 'ggtt_scan_full':
        v = _int_arg(value, 'ggtt_scan_full')
        if v not in (0, 1):
            raise StageError('ggtt_scan_full: 0 or 1')
        return 'ggtt_scan_full', str(v), ['xe-stage', 'scan-full', str(v)]
    if name == 'uapi':
        v = _int_arg(value, 'uapi')
        if v not in (0, 1):
            raise StageError('uapi: 1 opens the D2 window, 0 closes it')
        # The bigsurf-esp helper has no uapi verb. Returning None makes --sudo helper refuse this write.
        return 'uapi', str(v), None
    raise StageError(f'{name} is not a writable debug.bigsurfxe_ sysctl')


def write_command(name, value, sudo='password'):
    """(remote command, needs password on stdin) for one validated write."""
    oid, text, verb = check_write(name, value)
    if sudo == 'helper':
        if verb is None:
            raise StageError(f'the bigsurf-esp helper has no verb for {name}; use --sudo password')
        return 'sudo -n ' + HELPER + ' ' + ' '.join(shlex.quote(a) for a in verb), False
    if sudo != 'password':
        raise StageError(f'sudo mode {sudo!r}: password or helper')
    return f"sudo -S -p '' {SYSCTL} -w " + shlex.quote(f'{OID_PREFIX}{oid}={text}'), True


def sysctl_write(transport, name, value, sudo='password'):
    """Write one sysctl as root. Returns a record; `ok` is False when the kernel refused (EBUSY, EPERM, EINVAL)."""
    command, password = write_command(name, value, sudo)
    data = None
    if password:
        if not getattr(transport, 'sudo_password', None):
            raise StageError('--sudo password needs sudo_password in private/surface-access.json')
        data = (transport.sudo_password + '\n').encode()
    result = transport.run(command, data=data, timeout=60, secret=password)
    return {'name': name, 'value': check_write(name, value)[1], 'command': command, 'sudo': sudo,
            'exit': result.returncode, 'ok': result.returncode == 0,
            'stdout': result.stdout.decode(errors='replace').strip(),
            'stderr': result.stderr.decode(errors='replace').strip()}


def request_stage(transport, stage, sudo='password'):
    """Enqueue stage 1..6, 'abort' (99) or 'rc6' (glue-plan.md 2.2); the kernel returns before the stage runs."""
    if str(stage) == 'rc6':
        return sysctl_write(transport, 'rc6', 1, sudo)
    return sysctl_write(transport, 'stage', stage, sudo)


# ---------------------------------------------------------------------------
# Reads

READ_COMMAND = ('for o in ' + ' '.join(READ_OIDS) + '; do printf \'%s=\' "$o"; '
                f'if v=$({SYSCTL} -n {OID_PREFIX}$o 2>/dev/null); then printf \'%s\\n\' "$v"; '
                'else printf \'\\001absent\\n\'; fi; done')
RESULTS_COMMAND = f'{SYSCTL} -b {OID_PREFIX}results'
UAPI_STATS_COMMAND = f'{SYSCTL} -b {OID_PREFIX}uapi_stats'
RESULT_SIZES = {32: 8, 36: 9}   # ServiceSysctl.cpp adds index 8 for the userspace window with BSXE_UAPI.
LOG_RING_COMMAND = f'{SYSCTL} -b {OID_PREFIX}log'
BOOT_ARGS_COMMAND = f"{SYSCTL} -n kern.bootargs; printf '\\001\\n'; nvram boot-args 2>/dev/null || true"


def parse_sysctls(text):
    """READ_COMMAND output -> {oid: str or None (absent)}; numbers stay strings for the caller to check."""
    out = {}
    for line in text.splitlines():
        key, sep, value = line.partition('=')
        if not sep or key not in READ_OIDS:
            raise StageError(f'unexpected sysctl line {line!r}')
        out[key] = None if value == '\x01absent' else value
    missing = [o for o in READ_OIDS if o not in out]
    if missing:
        raise StageError('sysctl output lacks ' + ' '.join(missing))
    return out


def read_sysctls(transport):
    result = transport.run(READ_COMMAND, timeout=60)
    if result.returncode != 0:
        raise StageError(f'sysctl read exit {result.returncode}: {result.stderr.decode(errors="replace")}')
    return parse_sysctls(result.stdout.decode(errors='replace'))


def read_results(transport):
    """debug.bigsurfxe_results as 8 ints (d0/d1) or 9 (d2, index 8 = U), or None when the OID is absent (kext not
    loaded or not armed) or has another size."""
    result = transport.run(RESULTS_COMMAND, timeout=60)
    count = RESULT_SIZES.get(len(result.stdout or b''))
    if result.returncode != 0 or count is None:
        return None
    return list(struct.unpack(f'<{count}i', result.stdout))


def read_uapi_stats(transport):
    """debug.bigsurfxe_uapi_stats bytes (struct bsxe::UapiStats; tools/test-gpu-xe.py parse_uapi_stats checks the
    version and size), or None when the OID is absent (a d0/d1 kit) or unreadable."""
    result = transport.run(UAPI_STATS_COMMAND, timeout=60)
    return result.stdout if result.returncode == 0 and result.stdout else None


def read_log_ring(transport):
    result = transport.run(LOG_RING_COMMAND, timeout=120)
    return result.stdout if result.returncode == 0 else None


def read_boot_args(transport):
    """{'running': kern.bootargs of this boot, 'nvram': the next boot's NVRAM boot-args (None if unset)}."""
    result = transport.run(BOOT_ARGS_COMMAND, timeout=60)
    if result.returncode != 0:
        raise StageError(f'boot-args read exit {result.returncode}')
    running, _, nvram = result.stdout.decode(errors='replace').partition('\x01')
    nvram = nvram.strip()
    if nvram.startswith('boot-args'):
        nvram = nvram[len('boot-args'):].strip()
    return {'running': running.strip(), 'nvram': nvram or None}


# ---------------------------------------------------------------------------
# Boot-args (printed, never written)

def boot_args_plan(current, arm=True, ram=False, tlbto=None):
    """The boot-args a D1 boot needs (bigsurfxe=1, tlbto_us=0, no -v, no display-lane test args) from `current`.

    Returns current/proposed, the tokens added and removed and the exact surface.py command for the owner.
    `arm=False` only removes bigsurfxe=* (end of session, glue-plan.md 9.4 step 7).

    `ram=True` (#102, PLAN-102 C-5): the boot also runs DisplayEarly's RAM scanout. bigsurf-ram=3 and the GGTT
    window must already be there (tools/stage-display.py boot-args --mode ram-early-xe stages them) and are kept, as
    is #44's bigsurf-display=2 (it comes only with bigsurf-ram-xe=1); bigsurfxe=1 and bigsurf-ram-xe=1 are added; tlbto_us=0 is never added, and `tlbto` says what happens to the
    live tlbto_us=* tokens: 'keep' (as they are) or 'drop' (removed). Without `ram`, `tlbto` is refused.

    Legacy bigsurf-xe-display=* tokens are retained unchanged and ignored by the driver.
    """
    ram = bool(arm and ram)
    if ram and tlbto not in TLBTO_CHOICES:
        raise StageError('the ram-scanout plan needs an explicit --tlbto keep|drop (no silent tlbto_us carry-over)')
    if not ram and tlbto is not None:
        raise StageError('--tlbto belongs to an armed --ram-scanout plan')
    tokens = (current or '').split()
    kept, removed = [], []
    for token in tokens:
        name = token.split('=', 1)[0]
        drop = token.startswith('bigsurfxe=') and (not arm or token != 'bigsurfxe=1')
        if ram:
            ours = token in (RAM_ARM, XE_CONTRACT, FB_ADOPT_ARG) or name in GGTT_WINDOW_ARGS
            drop = drop or token == '-v' or (name == 'tlbto_us' and tlbto == 'drop')
            drop = drop or (not ours and any(name.startswith(p) for p in CONFLICTING_PREFIXES))
        elif arm:
            drop = drop or token == '-v' or (name == 'tlbto_us' and token != 'tlbto_us=0')
            drop = drop or any(name.startswith(p) for p in CONFLICTING_PREFIXES)
        if drop or token in kept:
            removed.append(token)
        else:
            kept.append(token)
    if ram:
        names = [t.split('=', 1)[0] for t in kept]
        missing = ([] if RAM_ARM in kept else [RAM_ARM]) + [f'{w}=...' for w in GGTT_WINDOW_ARGS if w not in names]
        if missing:
            raise StageError(f'the ram-scanout plan needs {" ".join(missing)} already staged (tools/stage-display.py '
                             'boot-args --mode ram-early-xe)')
    added = []
    if arm:
        for token in (('bigsurfxe=1', XE_CONTRACT) if ram else ('tlbto_us=0', 'bigsurfxe=1')):
            if token not in kept:
                kept.append(token)
                added.append(token)
    proposed = ' '.join(kept)
    plan = {'current': current, 'proposed': proposed, 'added': added, 'removed': removed,
            'changed': proposed != ' '.join(tokens),
            'command': 'python3 -I tools/surface.py boot-args ' + shlex.quote(proposed)}
    if ram:
        plan['ram_scanout'] = True
        plan['tlbto'] = {'choice': tlbto, 'kept': [t for t in kept if t.split('=', 1)[0] == 'tlbto_us']}
    return plan


# ---------------------------------------------------------------------------
# Kit install / uninstall (through tools/surface.py)

def sha256_bytes(data):
    return hashlib.sha256(data).hexdigest()


def tree_hashes(root, skip=()):
    root = Path(root)
    out = {}
    for path in sorted(root.rglob('*')):
        rel = path.relative_to(root).as_posix()
        if path.is_symlink():
            raise StageError(f'symlink in kit: {rel}')
        if path.is_file() and rel not in skip:
            out[rel] = sha256_bytes(path.read_bytes())
    return out


def verify_kit(kit):
    """Re-hash a prepare-xe-kit.py output (manifest.json, kit/, uninstall-kit/) against its manifest."""
    kit = Path(kit)
    manifest_path = kit / 'manifest.json'
    if not manifest_path.is_file():
        raise StageError(f'{kit} has no manifest.json (not a prepare-xe-kit.py kit)')
    manifest = json.loads(manifest_path.read_text())
    if manifest.get('tool') != 'tools/prepare-xe-kit.py' or manifest.get('schema') != 1:
        raise StageError(f'{manifest_path} is not a prepare-xe-kit.py schema 1 manifest')
    now = tree_hashes(kit, skip=('manifest.json',))
    if now != manifest.get('kit_files'):
        changed = sorted(k for k in set(now) | set(manifest.get('kit_files', {}))
                         if now.get(k) != manifest['kit_files'].get(k))
        raise StageError('kit differs from its manifest: ' + ', '.join(changed[:10]))
    for part in ('kit', 'uninstall-kit'):
        kit_json = json.loads((kit / part / 'kit.json').read_text())
        if kit_json.get('holder') != 'D' or kit_json.get('risk') != 'attended':
            raise StageError(f'{part}/kit.json must be holder D, risk attended')
    return manifest


def esp_config_sha(transport):
    """SHA-256 of EFI/OC/config.plist on the ESP (read-only mount through the existing helper verbs)."""
    mount = transport.run(f'sudo -n {HELPER} mount-ro', timeout=120)
    if mount.returncode != 0:
        raise StageError('helper mount-ro failed: ' + mount.stderr.decode(errors='replace'))
    try:
        data = transport.run(f'cat {MOUNT}/EFI/OC/config.plist', timeout=120)
    finally:
        transport.run(f'sudo -n {HELPER} unmount', timeout=120)
    if data.returncode != 0:
        raise StageError('cannot read the ESP config.plist')
    return sha256_bytes(data.stdout)


def _surface(argv, runner):
    command = [sys.executable, '-I', str(SURFACE)] + argv
    done = runner(command)
    if done.returncode != 0:
        raise StageError(f'surface.py {" ".join(argv)} exit {done.returncode}')
    return command


def _same_host(transport, access_path):
    access = load_access(access_path)
    if access is None or transport.host != default_host(access):
        raise StageError('install/uninstall go through tools/surface.py, which targets private/surface-access.json; '
                         f'--host {transport.host} differs')


def install(kit, transport, runner=subprocess.run, reboot=False, force_base=False, access_path=ACCESS):
    """Install the kit when the ESP still holds the config it was prepared from (else refuse unless force_base)."""
    kit = Path(kit).resolve()
    manifest = verify_kit(kit)
    _same_host(transport, access_path)
    esp = esp_config_sha(transport)
    if esp == manifest['staged_config_sha256']:
        return {'action': 'install', 'kit': str(kit), 'esp_config_sha256': esp, 'performed': False,
                'reason': 'already installed'}
    if esp != manifest['base_config_sha256'] and not force_base:
        raise StageError(f'the ESP config ({esp[:16]}) is neither the kit base ({manifest["base_config_sha256"][:16]}) '
                         'nor the kit; another lane installed since the kit was prepared. Re-prepare from the '
                         'installed kit, or pass --force-base after checking surface.py status')
    command = _surface(['install', str(kit / 'kit')] + (['--reboot'] if reboot else []), runner)
    return {'action': 'install', 'kit': str(kit), 'esp_config_sha256_before': esp, 'performed': True,
            'command': command}


def uninstall(kit, transport, runner=subprocess.run, reboot=False, access_path=ACCESS):
    """Install the kit's uninstall-kit/ (its base config, holder D) when the ESP holds exactly this kit."""
    kit = Path(kit).resolve()
    manifest = verify_kit(kit)
    _same_host(transport, access_path)
    esp = esp_config_sha(transport)
    if esp != manifest['staged_config_sha256']:
        raise StageError(f'the ESP config ({esp[:16]}) is not this kit ({manifest["staged_config_sha256"][:16]}); '
                         'nothing of ours to uninstall')
    command = _surface(['install', str(kit / 'uninstall-kit')] + (['--reboot'] if reboot else []), runner)
    return {'action': 'uninstall', 'kit': str(kit), 'esp_config_sha256_before': esp, 'performed': True,
            'command': command}


# ---------------------------------------------------------------------------
# D2 userland kit (userspace/BigSurfXe/bundle/build.py output) -> ~/bigsurf-xe/<kit id>/ on the Surface

USERLAND_BASE = '$HOME/bigsurf-xe'           # the ssh user's home; never a system directory
KIT_ID_RE = re.compile(r'[A-Za-z0-9][A-Za-z0-9._-]{0,63}\Z')
USERLAND_KIT_TOOL = 'userspace/BigSurfXe/bundle/build.py'
METAL_KIT_TOOL = 'userspace/BigSurfMetal/probe/prepare-kit.py'
# The ANV loader kit (#1037): the ICD, its libdrm and the manifest a Vulkan loader application is pointed at, or the
# complete WSI tools / Wine+DXVK kits that bundle Khronos libvulkan.1.dylib alongside them (#1037, #1039). Like the D2
# kit they are only copied below ~/bigsurf-xe/; nothing in them is installed or loaded by the system.
ICD_KIT_TOOL = 'userspace/BigSurfXe/icd/build.py'
WSI_TOOLS_KIT_TOOL = 'tools/build-vulkan-wsi-tools.py'
WINE_DXVK_KIT_TOOL = 'tools/stage-wine-dxvk.py'
IGT_XE_KIT_TOOL = 'tools/build-igt-xe.py'
VULKAN_CTS_KIT_TOOL = 'tools/build-vulkan-cts.py'
METAL_KIT_APPS = {'BigSurfMetalProbe.app':'org.bigsurf.MetalProbe',
                  'BigSurfMetalProbeSandbox.app':'org.bigsurf.MetalProbeSandbox',
                  'BigSurfMetalDiscovery.app':'org.bigsurf.MetalDiscovery',
                  'BigSurfMetalDiscoverySandbox.app':'org.bigsurf.MetalDiscoverySandbox'}
LEASE_COMMAND = f'cat {LEASE} 2>/dev/null || true'


def userland_dir(kit_id, incoming=False):
    """Remote directory of a kit id, as a double-quoted shell word ($HOME expands, the id is validated)."""
    if not KIT_ID_RE.match(kit_id or ''):
        raise StageError(f'kit id {kit_id!r}: letters, digits, ".", "_" and "-", at most 64')
    return f'"{USERLAND_BASE}/{".incoming/" if incoming else ""}{kit_id}"'


def verify_userland_kit(kit):
    """Re-hash a bundle/build.py output (its directory or its kit/) against kit.json; returns (kit dir, kit.json)."""
    kit = Path(kit).resolve()
    if (kit / 'kit' / 'kit.json').is_file():
        kit = kit / 'kit'
    meta_path = kit / 'kit.json'
    if not meta_path.is_file():
        raise StageError(f'{kit} has no kit.json (not a {USERLAND_KIT_TOOL} kit)')
    meta = json.loads(meta_path.read_text())
    if meta.get('schema') != 1 or meta.get('tool') not in (USERLAND_KIT_TOOL, METAL_KIT_TOOL, ICD_KIT_TOOL,
                                                           WSI_TOOLS_KIT_TOOL, WINE_DXVK_KIT_TOOL,
                                                           IGT_XE_KIT_TOOL, VULKAN_CTS_KIT_TOOL):
        raise StageError(f'{meta_path} is not a recognized schema 1 userland kit')
    if meta.get('tool') == USERLAND_KIT_TOOL:
        files = meta.get('files')
        reserved = isinstance(files, dict) and any(any(k.startswith(app + '/') for app in METAL_KIT_APPS) for k in files)
        if meta.get('kind') == 'bigsurf-metal-probe' or meta.get('apps') == METAL_KIT_APPS or reserved:
            raise StageError('Metal kit content cannot use the D2 producer')
    if meta.get('tool') == METAL_KIT_TOOL:
        if not isinstance(meta.get('files'), dict) or meta.get('kind') != 'bigsurf-metal-probe' or meta.get('apps') != METAL_KIT_APPS or any(
                not isinstance(meta.get(k),str) or not re.fullmatch(r'[0-9a-f]{64}', meta[k]) for k in ('source_build_sha256','d36_build_sha256')):
            raise StageError('invalid Metal kit identity or provenance')
        if any(not any(k.startswith(app+'/') for app in METAL_KIT_APPS) for k in meta['files']):
            raise StageError('unexpected file outside Metal apps')
        for app in METAL_KIT_APPS:
            for rel in ('Contents/Info.plist','Contents/MacOS/bsmtl-probe','Contents/Resources/probe.metallib',
                        'Contents/Frameworks/BigSurfMTLDriver.bundle/Contents/MacOS/BigSurfMTLDriver',
                        'Contents/Frameworks/BigSurfMTLDriver.bundle/Contents/MacOS/libnvmtl_translate.dylib',
                        'Contents/Frameworks/BigSurfMTLDriver.bundle/Contents/MacOS/libdrm.2.dylib',
                        'Contents/Frameworks/BigSurfMTLDriver.bundle/Contents/MacOS/libvulkan_intel.dylib'):
                if f'{app}/{rel}' not in meta.get('files', {}): raise StageError(f'Metal kit missing {app}/{rel}')
    if not isinstance(meta.get('id'), str): raise StageError('invalid kit id type')
    userland_dir(meta.get('id'))
    now = tree_hashes(kit, skip=('kit.json',))
    if now != meta.get('files'):
        changed = sorted(k for k in set(now) | set(meta.get('files') or {}) if now.get(k) != (meta.get('files') or {}).get(k))
        raise StageError('userland kit differs from its kit.json: ' + ', '.join(changed[:10]))
    if meta.get('tool') == METAL_KIT_TOOL:
        for app, ident in METAL_KIT_APPS.items():
            path=kit/app
            try:
                info=plistlib.loads((path/'Contents/Info.plist').read_bytes())
                verify=subprocess.run(['codesign','--verify','--strict','--deep',str(path)],capture_output=True)
                ent=subprocess.run(['codesign','-d','--entitlements','-','--xml',str(path)],capture_output=True)
                actual=plistlib.loads(ent.stdout) if ent.returncode==0 else None
            except (OSError, ValueError, plistlib.InvalidFileException) as error:
                raise StageError(f'{app}: cannot verify identity/signature: {error}') from None
            expected={} if 'Discovery' in app else {'com.apple.security.cs.disable-library-validation':True}
            if app.endswith('Sandbox.app'): expected['com.apple.security.app-sandbox']=True
            if info.get('CFBundleIdentifier')!=ident or info.get('CFBundleExecutable')!='bsmtl-probe' or verify.returncode or actual!=expected or any(type(v) is not bool for v in actual.values()):
                raise StageError(f'{app}: invalid identity, signature or entitlements')
    return kit, meta


def kit_tar(kit):
    """The kit tree as an uncompressed tar: sorted names, mtime 0, owner 0, mode kept (executables 0755)."""
    buffer = io.BytesIO()
    with tarfile.open(fileobj=buffer, mode='w', format=tarfile.PAX_FORMAT) as tar:
        for path in sorted(Path(kit).rglob('*')):
            info = tar.gettarinfo(str(path), path.relative_to(kit).as_posix())
            info.mtime, info.uid, info.gid, info.uname, info.gname = 0, 0, 0, '', ''
            info.mode = 0o755 if path.is_dir() or path.stat().st_mode & 0o111 else 0o644
            if path.is_file():
                with open(path, 'rb') as stream:
                    tar.addfile(info, stream)
            else:
                tar.addfile(info)
    return buffer.getvalue()


def remote_userland_hashes(transport, kit_id, incoming=False):
    """{relative path: sha256} of the remote kit directory, or None when it does not exist."""
    where = userland_dir(kit_id, incoming)
    result = transport.run(f'if [ -d {where} ]; then cd {where} && find . -type f -exec shasum -a 256 {{}} + ; '
                           'else echo bsxe-kit-absent; fi', timeout=300)
    if result.returncode != 0:
        raise StageError(f'remote hash listing exit {result.returncode}: {result.stderr.decode(errors="replace")}')
    text = result.stdout.decode(errors='replace')
    if text.strip() == 'bsxe-kit-absent':
        return None
    hashes = {}
    for line in text.splitlines():
        digest, _, name = line.partition('  ')
        if not re.fullmatch(r'[0-9a-f]{64}', digest) or not name.startswith('./'):
            raise StageError(f'unexpected shasum line {line!r}')
        hashes[name[2:]] = digest
    return hashes


def lease_holder(transport):
    text = transport.run(LEASE_COMMAND, timeout=60).stdout.decode(errors='replace').strip()
    try:
        return json.loads(text).get('holder') if text else None
    except ValueError:
        return '<unreadable>'


def push_userland(kit, transport, dry_run=False, access_path=ACCESS, holder='D'):
    """Copy a userland kit to ~/bigsurf-xe/<id>/ (staged in ~/bigsurf-xe/.incoming/<id>, verified, then renamed).

    Idempotent for the same contents; a different kit under the same id is refused (build a new kit instead).
    Nothing is installed or run, no sudo is used, and nothing outside ~/bigsurf-xe/ is written."""
    kit, meta = verify_userland_kit(kit)
    _same_host(transport, access_path)
    held = lease_holder(transport)
    if held != holder:
        raise StageError(f'the Surface lease is held by {held!r}, not {holder} (tools/surface.py lease take {holder})')
    kit_id = meta['id']
    want = tree_hashes(kit)                     # kit.json included: it travels with the kit
    record = {'action': 'push-userland', 'kit': str(kit), 'kit_id': kit_id,
              'remote_dir': f'~/bigsurf-xe/{kit_id}', 'files': len(want), 'performed': False, 'dry_run': dry_run}
    present = remote_userland_hashes(transport, kit_id)
    if present == want:
        return dict(record, reason='already present with identical contents')
    if present is not None:
        raise StageError(f'~/bigsurf-xe/{kit_id} exists with different contents; never overwritten (new kit id)')
    data = kit_tar(kit)
    record['tar_sha256'] = sha256_bytes(data)
    record['tar_bytes'] = len(data)
    if dry_run:
        return dict(record, reason='dry run: nothing written')
    incoming = userland_dir(kit_id, incoming=True)
    unpack = (f'umask 077 && mkdir -p "{USERLAND_BASE}/.incoming" && chmod 700 "{USERLAND_BASE}" && '
              f'rm -rf {incoming} && mkdir {incoming} && tar -xf - -C {incoming}')
    result = transport.run(unpack, data=data, timeout=900)
    if result.returncode != 0:
        raise StageError(f'unpack exit {result.returncode}: {result.stderr.decode(errors="replace")}')
    staged = remote_userland_hashes(transport, kit_id, incoming=True)
    if staged != want:
        bad = sorted(k for k in set(want) | set(staged or {}) if want.get(k) != (staged or {}).get(k))
        raise StageError('staged copy differs from the kit: ' + ', '.join(bad[:10]))
    final = userland_dir(kit_id)
    result = transport.run(f'[ ! -e {final} ] && mv {incoming} {final}', timeout=60)
    if result.returncode != 0:
        raise StageError(f'rename into {final} failed (exit {result.returncode})')
    if remote_userland_hashes(transport, kit_id) != want:
        raise StageError(f'~/bigsurf-xe/{kit_id} differs from the kit after the rename')
    return dict(record, performed=True, reason='copied and verified')


# ---------------------------------------------------------------------------
# CLI

def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--host', help='ssh target (default user@host from private/surface-access.json)')
    parser.add_argument('--access', type=Path, default=ACCESS)
    parser.add_argument('--sudo', choices=('password', 'helper'), default='password')
    sub = parser.add_subparsers(dest='command', required=True)
    for name in ('install', 'uninstall'):
        p = sub.add_parser(name)
        p.add_argument('kit', type=Path)
        p.add_argument('--reboot', action='store_true')
        if name == 'install':
            p.add_argument('--force-base', action='store_true')
    bootargs = sub.add_parser('boot-args')
    bootargs.add_argument('--disarm', action='store_true')
    bootargs.add_argument('--ram-scanout', action='store_true',
                          help='#102: keep DisplayEarly\'s bigsurf-ram=3 and window, add bigsurf-ram-xe=1; needs --tlbto')
    bootargs.add_argument('--tlbto', choices=TLBTO_CHOICES,
                          help='with --ram-scanout, required: keep or drop the live tlbto_us=* token (never added)')
    sub.add_parser('status')
    stage = sub.add_parser('stage')
    stage.add_argument('value', help='1..6 or abort')
    stage.add_argument('--scan-full', type=int, choices=(0, 1), default=None,
                       help='write debug.bigsurfxe_ggtt_scan_full first (A40 item 2; read by stage 2a)')
    sub.add_parser('rc6')
    sub.add_parser('wdog').add_argument('seconds', type=int)
    sub.add_parser('env').add_argument('value')
    sub.add_parser('clear-guard')
    sub.add_parser('clear-power-guard', help='#109 D5: delete NVRAM bigsurf-gpu-power-guard (the next boot uses '
                   'its GPU power level again)')
    sub.add_parser('scan-full').add_argument('value', type=int, choices=(0, 1))
    sub.add_parser('uapi').add_argument('value', type=int, choices=(0, 1))
    push = sub.add_parser('push-userland')
    push.add_argument('kit', type=Path, help='userspace/BigSurfXe/bundle/build.py output (or its kit/)')
    push.add_argument('--dry-run', action='store_true', help='verify and compare only; write nothing')
    push.add_argument('--lease-holder', default='D', help='lane that must hold the Surface lease (as test-gpu-xe.py)')
    args = parser.parse_args(argv)
    try:
        if args.command == 'boot-args' and (args.ram_scanout or args.tlbto):
            if args.disarm:
                raise StageError('--disarm takes neither --ram-scanout nor --tlbto')
            boot_args_plan('bigsurf-ram=3 bigsurf-ggtt-start=0 bigsurf-ggtt-bytes=0 ' + FB_ADOPT_ARG,
                           ram=args.ram_scanout, tlbto=args.tlbto)   # validate before any ssh
        transport = make_transport(args.host, args.access)
        if args.command == 'install':
            out = install(args.kit, transport, reboot=args.reboot, force_base=args.force_base,
                          access_path=args.access)
        elif args.command == 'uninstall':
            out = uninstall(args.kit, transport, reboot=args.reboot, access_path=args.access)
        elif args.command == 'boot-args':
            live = read_boot_args(transport)
            # NVRAM unset: the running boot-args (OpenCore's) are what the next boot gets, so plan from them
            out = dict(boot_args_plan(live['nvram'] if live['nvram'] is not None else live['running'],
                                      arm=not args.disarm, ram=args.ram_scanout, tlbto=args.tlbto),
                       running=live['running'],
                       note='Not applied. The owner applies the command (boot-args are shared with other lanes).')
        elif args.command == 'status':
            out = {'sysctl': read_sysctls(transport), 'results': read_results(transport)}
        elif args.command == 'push-userland':
            out = push_userland(args.kit, transport, dry_run=args.dry_run, access_path=args.access,
                               holder=args.lease_holder)
        else:
            name, value = {'stage': ('stage', getattr(args, 'value', None)), 'rc6': ('rc6', 1),
                           'wdog': ('wdog', getattr(args, 'seconds', None)), 'env': ('env', getattr(args, 'value', None)),
                           'clear-guard': ('clear_guard', 1),
                           'clear-power-guard': ('gpu_power_clear_guard', 1),
                           'scan-full': ('ggtt_scan_full', getattr(args, 'value', None)),
                           'uapi': ('uapi', getattr(args, 'value', None))}[args.command]
            if name in ('stage', 'rc6', 'uapi'):
                print('warning: no run-condition prechecks (PLAN.md 6.2); use test-gpu-xe.py remote for stage runs',
                      file=sys.stderr)
            if name == 'stage' and args.scan_full is not None:
                first = sysctl_write(transport, 'ggtt_scan_full', args.scan_full, args.sudo)
                if not first['ok']:
                    print(json.dumps(first, indent=2))
                    return 1
            out = sysctl_write(transport, name, value, args.sudo)
    except StageError as error:
        print(f'stage-xe: {error}', file=sys.stderr)
        return 2
    print(json.dumps(out, indent=2))
    return 0 if out.get('ok', True) else 1


if __name__ == '__main__':
    raise SystemExit(main())
