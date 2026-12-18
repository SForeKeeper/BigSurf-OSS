#!/usr/bin/env python3
"""Prepare, install, and roll back the system BigSurf Metal bundle. Run with python3 -I."""
import argparse
from datetime import datetime, timezone
import hashlib
import json
from pathlib import Path
import plistlib
import re
import runpy
import secrets
import shutil
import struct
import subprocess
import sys
import time

ROOT = Path(__file__).resolve().parent.parent
A = runpy.run_path(str(ROOT / 'tools/stage-auxkc.py'))
X = runpy.run_path(str(ROOT / 'tools/stage-xe.py'))
BUNDLE = 'BigSurfMTLDriver.bundle'
TARGET = '/Library/GPUBundles/' + BUNDLE
BACKUPS = '/Library/BigSurf/metal-backup'
STAGING = '/Users/Shared/bigsurf-auxkc/incoming'
BINARIES = ('libdrm.2.dylib', 'libvulkan_intel.dylib', 'libnvmtl_translate.dylib', 'bigsurf-shaderfill', 'BigSurfMTLDriver')
# Present from kit 028 on (#112 V0) and kit 030 on (#105 N6.3, the AIR->NIR frontend beside the ICD); a kit without
# them is still a valid kit. libbsvdec_vt.dylib (#428, #435) and libbsvenc_vt.dylib (#466, #773): the VideoToolbox
# decoder and encoder built with build.py --video / --video-enc; the plugin dlopens them beside itself under
# bigsurf-metal-vtdec=N and bigsurf-metal-vtenc=N, and the stub stays for N=0.
OPTIONAL_BINARIES = ('libbsvstub.dylib', 'libbigsurf_air2nir.dylib', 'libbsvdec_vt.dylib', 'libbsvenc_vt.dylib')


def bundle_binaries(bundle):
    """The bundle's Mach-O files in signing order: nested code first, the plugin executable last."""
    macos = Path(bundle) / 'Contents/MacOS'
    return BINARIES[:-1] + tuple(n for n in OPTIONAL_BINARIES if (macos / n).is_file()) + BINARIES[-1:]
TOOL = 'tools/stage-metal-plugin.py'
q = A['q']
# The daemon fills the shared shader store. Clients submit recipes through writable spools.
STORE = '/Library/GPUBundles/BigSurfShaderStore'
SPOOL_ALT = '/private/var/tmp/BigSurfShaderSpool'   # nvmtl_shader_store.h NVMTL_SHADER_SPOOL_ALT: WindowServer's spool
FILL_LABEL = 'org.bigsurf.shaderfill'
FILL_PLIST_NAME = FILL_LABEL + '.plist'
FILL_PLIST = '/Library/LaunchDaemons/' + FILL_PLIST_NAME
FILL_LOG = '/Library/Logs/BigSurf/shaderfill.log'
FILL_BUDGET_S = 900                # wall-clock budget per run; the next start continues from state.json
# The kit pins the generated LaunchDaemon plist by hash. Rebuild the kit when these options change.
FILL_AC_ONLY = True                # the fill runs only on AC power (a power-source change starts it again)
FILL_NOTIFY_USER = False           # no user-visible notification: shaderfill.log, state.json, notify_post only
FILL_EXPORT_DIR = None             # no export of the recipe set; a path here makes each run copy recipes/ there


def fill_plist():
    """The LaunchDaemon: GPU up (IOKit match), kit install (plugin executable), and with FILL_AC_ONLY a power-source change."""
    args = [TARGET + '/Contents/MacOS/bigsurf-shaderfill', '--store', STORE, '--budget', str(FILL_BUDGET_S)]
    args += ['--ac-only'] * FILL_AC_ONLY + ['--notify-user'] * FILL_NOTIFY_USER + (['--export', FILL_EXPORT_DIR] if FILL_EXPORT_DIR else [])
    events = {'com.apple.iokit.matching': {FILL_LABEL + '.accel': {'IOProviderClass': 'BigSurfAccel', 'IOMatchLaunchStream': True}}}
    if FILL_AC_ONLY:
        events['com.apple.notifyd.matching'] = {FILL_LABEL + '.power': {'Notification': 'com.apple.system.powersources.source'}}
    return {'Label': FILL_LABEL, 'ProgramArguments': args,
            # The plugin's caches are the store; no other NVMTL_* variable (the translator reads some).
            'EnvironmentVariables': {'NVMTL_AIRCACHE': STORE + '/aircache', 'NVMTL_SPVCACHE_MAX_MB': '0'},
            # launchd spawns a job at most once per ThrottleInterval, a kickstart too: at 600 a kickstart after a run
            # shorter than that sat in "spawn scheduled" until 600 s after its start (#620). A budget-spent run (exit 75)
            # outlasts the interval and restarts at once either way; a failed device init retries every 30 s.
            'RunAtLoad': True, 'KeepAlive': {'SuccessfulExit': False}, 'ThrottleInterval': 30,
            'WatchPaths': [TARGET + '/Contents/MacOS/BigSurfMTLDriver'], 'LaunchEvents': events,
            'ProcessType': 'Background', 'LowPriorityIO': True, 'LowPriorityBackgroundIO': True, 'Nice': 20, 'Umask': 0o022,
            'StandardOutPath': FILL_LOG, 'StandardErrorPath': FILL_LOG}


BOOTSTRAP_TRIES = 15   # one try a second while launchd finishes removing the old job


def store_script(plist, plist_sha):
    """Creates the store (root:wheel, 0755, spool 1733), the second spool WindowServer's sandbox may write (root:wheel
    1733, nvmtl_shader_store.h NVMTL_SHADER_SPOOL_ALT) and (re)loads the daemon from the staged plist."""
    dirs = [STORE] + [STORE + '/' + d for d in ('aircache', 'spvcache', 'nircache', 'recipes', 'spool')]
    return ('set -e; umask 022; '
            f'test "$(shasum -a 256 < {q(plist)} | cut -d" " -f1)" = {q(plist_sha)}; '
            f'mkdir -p {" ".join(q(d) for d in dirs)} /Library/Logs/BigSurf; '
            f'test ! -L {q(SPOOL_ALT)} || rm -f {q(SPOOL_ALT)}; mkdir -p {q(SPOOL_ALT)}; '
            f'chown root:wheel {" ".join(q(d) for d in dirs)} {q(SPOOL_ALT)}; chmod 0755 {" ".join(q(d) for d in dirs[:-1])}; '
            f'chmod 1733 {q(dirs[-1])} {q(SPOOL_ALT)}; '
            f'launchctl bootout system/{FILL_LABEL} 2>/dev/null || true; '
            f'install -m 0644 -o root -g wheel {q(plist)} {q(FILL_PLIST)}; '
            # The place step's rename fires the job's WatchPaths, so a fill is often running here; bootout returns
            # while launchd still tears it down and an immediate bootstrap fails "5: Input/output error" (#880).
            f'n=0; until launchctl bootstrap system {q(FILL_PLIST)}; do n=$((n+1)); test $n -lt {BOOTSTRAP_TRIES}; '
            'sleep 1; done')


def unload_script():
    """Stops and removes the daemon. The store stays: its names are content-addressed, and a plugin without the
    store lookup never reads it."""
    return f'launchctl bootout system/{FILL_LABEL} 2>/dev/null || true; rm -f {q(FILL_PLIST)}'


def sha(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


def macho_uuid(path):
    """LC_UUID of a thin 64-bit Mach-O as nvmtl_image_ident prints it, or None."""
    data = Path(path).read_bytes()
    if len(data) < 32 or struct.unpack_from('<I', data)[0] != 0xfeedfacf:
        return None
    ncmds, at = struct.unpack_from('<I', data, 16)[0], 32
    for _ in range(ncmds):
        if at + 8 > len(data):
            return None
        cmd, size = struct.unpack_from('<II', data, at)
        if cmd == 0x1b and size >= 24 and at + 24 <= len(data):
            u = data[at + 8:at + 24].hex().upper()
            return f'{u[:8]}-{u[8:12]}-{u[12:16]}-{u[16:20]}-{u[20:]}'
        if size < 8:
            return None
        at += size
    return None


def write_translator_sidecar(dest, name='libnvmtl_translate.dylib'):
    """PLAN-rest R2-P2: the signed translator's LC_UUID and SHA-256, so the plugin need not hash 14.6 MB per process.
    Written after the translator is signed (signing changes its bytes, not its UUID); without a UUID none is written
    and the plugin hashes the file. #105 N6.3: the same for the frontend library (its nir cache tag,
    plugin/nvmtl_bsn_lib.h) when the kit has one."""
    dylib = dest / 'Contents/MacOS' / name
    uuid = macho_uuid(dylib) if dylib.is_file() else None
    if uuid:
        (dest / 'Contents/Resources').mkdir(exist_ok=True)
        (dest / 'Contents/Resources' / f'{name}.sha256').write_text(f'{uuid} {sha(dylib)}\n')


def check_bundle(path):
    info = plistlib.loads((path / 'Contents/Info.plist').read_bytes())
    if info.get('CFBundleIdentifier') != 'org.bigsurf.BigSurfMTLDriver' or info.get('CFBundleExecutable') != 'BigSurfMTLDriver' or info.get('NSPrincipalClass') != 'BigSurfMTLDevice':
        raise ValueError('unexpected plugin identity')
    for name in bundle_binaries(path):
        subprocess.run(['codesign', '--verify', '--strict', str(path / 'Contents/MacOS' / name)], check=True, capture_output=True)
    subprocess.run(['codesign', '--verify', '--strict', '--deep', str(path)], check=True, capture_output=True)


def prepare(build, output):
    build, output = Path(build).resolve(), Path(output).resolve()
    if output.exists() or output.is_relative_to(build) or build.is_relative_to(output):
        raise ValueError('output must be new and separate from build')
    if not re.fullmatch(r'[A-Za-z0-9][A-Za-z0-9._-]{0,63}', output.name):
        raise ValueError('invalid kit name')
    record = json.loads((build / 'build.json').read_text())
    source = build / BUNDLE
    files = A['tree_hashes'](source)
    expected = {k[len(BUNDLE)+1:]: v for k, v in record.get('files', {}).items() if k.startswith(BUNDLE + '/')}
    if record.get('pass') is not True or not files or files != expected:
        raise ValueError('bundle differs from passing Metal build')
    output.mkdir(parents=True)
    dest = output / BUNDLE
    shutil.copytree(source, dest)
    for name in bundle_binaries(dest):
        subprocess.run(['codesign', '--force', '--sign', '-', str(dest / 'Contents/MacOS' / name)], check=True, capture_output=True)
    write_translator_sidecar(dest)
    write_translator_sidecar(dest, 'libbigsurf_air2nir.dylib')
    subprocess.run(['codesign', '--force', '--sign', '-', str(dest)], check=True, capture_output=True)
    check_bundle(dest)
    (output / FILL_PLIST_NAME).write_bytes(plistlib.dumps(fill_plist(), sort_keys=True))
    manifest = {'schema': 1, 'tool': TOOL, 'name': output.name, 'build_sha256': sha(build / 'build.json'),
                'files': A['tree_hashes'](dest), 'daemon': {'plist': FILL_PLIST_NAME, 'sha256': sha(output / FILL_PLIST_NAME)}}
    (output / 'manifest.json').write_text(json.dumps(manifest, indent=2) + '\n')
    return manifest


def verify(kit):
    kit = Path(kit).resolve()
    manifest = json.loads((kit / 'manifest.json').read_text())
    if manifest.get('schema') != 1 or manifest.get('tool') != TOOL or not re.fullmatch(r'[A-Za-z0-9][A-Za-z0-9._-]{0,63}', manifest.get('name', '')):
        raise ValueError('invalid plugin kit manifest')
    if A['tree_hashes'](kit / BUNDLE) != manifest.get('files'):
        raise ValueError('plugin kit differs from manifest')
    daemon = manifest.get('daemon')
    if daemon is not None and (daemon.get('plist') != FILL_PLIST_NAME or sha(kit / FILL_PLIST_NAME) != daemon.get('sha256')):
        raise ValueError('shader fill daemon differs from manifest')
    check_bundle(kit / BUNDLE)
    return kit, manifest


def remote_tree(run, phase, path):
    code, out = run.run(phase, 'hashes', A['bundle_hash_command'](path))
    if code:
        raise ValueError('remote hash census failed')
    return A['remote_hashes'](out)


# macOS runs `system_profiler -xml -micro` (and its `-nospawn -xml SPAirPortDataType` child) a few minutes into a
# boot; run Z8's first install was refused on it at 2 min of uptime. The guard waits this long for config readers that
# are all system_profiler to exit, polling, before it refuses. kmutil and the kext tools refuse at once.
READER_WAIT_S = 120
READER_POLL_S = 5


def is_profiler(line):
    return bool(line.split()) and line.split()[0].rsplit('/', 1)[-1] == 'system_profiler'


def wait_profilers(run, clock=time.monotonic, sleep=time.sleep):
    """(seconds waited, readers seen at the last poll): polls the guard's process list while every config reader is
    system_profiler, up to READER_WAIT_S."""
    start = clock()
    while True:
        _, ps = run.run('wait', 'processes', A['GUARDS']['processes'])
        _, readers = A['processes_live'](ps)
        waited = clock() - start
        if not readers or not all(is_profiler(r) for r in readers) or waited >= READER_WAIT_S:
            return round(waited, 1), readers
        sleep(min(READER_POLL_S, READER_WAIT_S - waited))


def run_stamp(output):
    """The name of this invocation's staging folder, backup and prepared copy: the evidence directory's basename
    (cut to 40) plus UTC time and a random tag. Run Z8's second install failed at unpack because the staging folder
    was named after the basename alone and an earlier run (Z5) with the same basename had left its folder."""
    base = re.sub(r'[^A-Za-z0-9._-]', '-', Path(output).name)[:40] or 'run'
    return '%s-%s-%s' % (base, datetime.now(timezone.utc).strftime('%Y%m%dT%H%M%SZ'), secrets.token_hex(3))


def refusal(checks, waited):
    """The refusal line: each failed guard with what it saw."""
    out = []
    for c in checks:
        if c.get('pass'):
            continue
        seen = json.dumps(c.get('value'))
        if c.get('check') == 'AUX-NO-CONFIG-READER':
            seen += ' still running after waiting %s s for system_profiler' % waited
        out.append('%s: %s' % (c.get('check', '?'), seen))
    return 'guard failed (%s); nothing changed' % '; '.join(out)


def operate(action, kit, output, transport, holder, receipt_path=None):
    kit, manifest = verify(kit)
    output = Path(output)
    if output.exists():
        raise ValueError('evidence directory must be new')
    A['select_profile']('accel')
    run = A['Run'](output, transport, holder)
    run.record.update({'action': 'metal-' + action, 'kit': str(kit)})
    waited, _ = wait_profilers(run)
    run.record['config_reader_wait_s'] = waited
    # No AUX-NO-XE-STAGE: that guard keeps kmutil's kext starts away from a BigSurfXe that is busy on the GPU. This
    # install runs no kmutil (files are placed by rename, one launchd job is reloaded).
    checks = run.guards('status', xe_stage=False)
    if any(not c['pass'] for c in checks):
        return A['finish'](run, 'refused', refusal(checks, waited))
    if action == 'rollback':
        receipt = json.loads(Path(receipt_path).read_text())
        if receipt.get('tool') != TOOL or receipt.get('files') != manifest['files']:
            raise ValueError('receipt does not match kit')
        backup = receipt['backup']
        if not re.fullmatch(re.escape(BACKUPS) + r'/[A-Za-z0-9][A-Za-z0-9._-]{0,63}', backup):
            raise ValueError('invalid backup path')
        current = remote_tree(run, 'current', TARGET)
        if receipt['before'] is not None and remote_tree(run, 'backup', backup + '/' + BUNDLE) != receipt['before']:
            return A['finish'](run, 'refused', 'backup differs; nothing changed')
        code, _ = run.run('rollback', 'daemon', A['sudo_sh'](unload_script()), sudo=True)
        if code:
            return A['finish'](run, 'failed', 'shader fill daemon could not be removed; plugin unchanged')
        # Preserve even a failed-verification target; the receipt and verified backup
        # permit recovery when interruption left the target absent.
        script = f'set -e; test ! -e {q(backup + "/installed")}; '
        if current is not None:
            script += f'mv {q(TARGET)} {q(backup + "/installed")}; '
        else:
            script += f'test ! -e {q(TARGET)}; '
        if receipt['before'] is not None:
            script += f'mv {q(backup + "/" + BUNDLE)} {q(TARGET)}'
        else:
            script += ':'
        code, _ = run.run('rollback', 'restore', A['sudo_sh'](script), sudo=True)
        after = remote_tree(run, 'after', TARGET)
        if code or after != receipt['before']:
            return A['finish'](run, 'failed', 'rollback incomplete; inspect backup and raw evidence')
        return A['finish'](run, 'removed', 'original plugin state restored')
    stamp = run_stamp(output)
    if not re.fullmatch(r'[A-Za-z0-9][A-Za-z0-9._-]{0,63}', stamp):
        raise ValueError('invalid evidence directory name')
    run.record['stamp'] = stamp
    backup = BACKUPS + '/' + stamp
    incoming = STAGING + '/metal-' + stamp
    new = '/Library/GPUBundles/.BigSurfMTLDriver.' + stamp + '.new'
    code, _ = run.run('before', 'types', f'if [ -e {q(TARGET)} ]; then test -d {q(TARGET)} && test ! -L {q(TARGET)} && test -z "$(find {q(TARGET)} ! -type d ! -type f -print -quit)"; fi')
    if code:
        return A['finish'](run, 'refused', 'existing target has unsupported file types')
    before = remote_tree(run, 'before', TARGET)
    receipt = {'schema': 1, 'tool': TOOL, 'backup': backup, 'before': before, 'files': manifest['files'],
               'staging': incoming}
    (output / 'receipt.json').write_text(json.dumps(receipt, indent=2) + '\n')
    script = f'umask 022; test ! -e {q(incoming)} && mkdir -p {q(incoming)} && tar -xf - -C {q(incoming)}'
    code, _ = run.run('stage', 'unpack', script, data=X['kit_tar'](kit))
    if code or remote_tree(run, 'staged', incoming + '/' + BUNDLE) != manifest['files']:
        return A['finish'](run, 'failed', 'staging failed; target unchanged')
    script = f'set -e; test ! -e {q(backup)}; test ! -e {q(new)}; mkdir -p {q(BACKUPS)} /Library/GPUBundles; mkdir {q(backup)}; ditto {q(incoming + "/" + BUNDLE)} {q(new)}; chown -R root:wheel {q(new)}; chmod -R go-w {q(new)}; test -z "$(find {q(new)} \\( ! -user root -o ! -group wheel -o -perm -022 \\) -print -quit)"; codesign --verify --strict --deep {q(new)}'
    code, _ = run.run('install', 'prepare', A['sudo_sh'](script), sudo=True)
    if code or remote_tree(run, 'new', new) != manifest['files']:
        return A['finish'](run, 'failed', 'prepared copy failed verification; target unchanged')
    if remote_tree(run, 'recheck', TARGET) != before:
        return A['finish'](run, 'refused', 'target changed; nothing replaced')
    script = 'set -e; '
    if before is not None:
        script += f'mv {q(TARGET)} {q(backup + "/" + BUNDLE)}; trap \'mv {q(backup + "/" + BUNDLE)} {q(TARGET)}\' EXIT; '
    else:
        script += f'test ! -e {q(TARGET)}; '
    script += f'mv {q(new)} {q(TARGET)}; trap - EXIT'
    code, _ = run.run('install', 'place', A['sudo_sh'](script), sudo=True)
    if code or remote_tree(run, 'after', TARGET) != manifest['files']:
        return A['finish'](run, 'failed', 'installation incomplete; inspect receipt and backup')
    if before is not None and remote_tree(run, 'backup', backup + '/' + BUNDLE) != before:
        return A['finish'](run, 'failed', 'backup verification failed; inspect receipt and backup')
    daemon = manifest.get('daemon')
    if daemon:
        code, _ = run.run('daemon', 'load', A['sudo_sh'](store_script(incoming + '/' + FILL_PLIST_NAME, daemon['sha256'])), sudo=True)
        if code:
            return A['finish'](run, 'failed', 'plugin installed; shader store or fill daemon setup failed')
    # the staging folder is this invocation's own (run_stamp) and nothing reads it once installed; a failed run keeps it
    code, _ = run.run('cleanup', 'staging', f'rm -rf {q(incoming)}')
    left = '' if not code else '; staging folder not removed: ' + incoming
    if daemon:
        return A['finish'](run, 'recorded', 'system plugin installed, shader store and fill daemon loaded; receipt saved' + left)
    return A['finish'](run, 'recorded', 'system plugin installed; receipt saved' + left)


def main():
    p = argparse.ArgumentParser(description=__doc__)
    sub = p.add_subparsers(dest='action', required=True)
    prep = sub.add_parser('prepare'); prep.add_argument('--build', required=True); prep.add_argument('--output', required=True)
    for name in ('install', 'rollback'):
        s = sub.add_parser(name); s.add_argument('kit'); s.add_argument('--output', required=True); s.add_argument('--host'); s.add_argument('--access', type=Path, default=A['ACCESS']); s.add_argument('--lease-holder', default='D')
        if name == 'rollback': s.add_argument('--receipt', required=True)
    args = p.parse_args()
    try:
        if args.action == 'prepare':
            print(json.dumps(prepare(args.build, args.output), indent=2)); return 0
        return operate(args.action, args.kit, args.output, X['make_transport'](args.host, args.access), args.lease_holder, getattr(args, 'receipt', None))
    except (ValueError, OSError, subprocess.CalledProcessError, A['AuxError']) as e:
        print(f'{TOOL}: {e}', file=sys.stderr); return 1

if __name__ == '__main__':
    raise SystemExit(main())
