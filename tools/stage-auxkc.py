#!/usr/bin/env python3
"""Put org.bigsurf.Display (#44) into the Surface's Auxiliary Kernel Collection, and take it out again. python3 -I.

The framebuffer bundle links IOGraphicsFamily, so OpenCore cannot inject it: it lives in
/Library/Extensions and loads from the AuxKC, in the same matching round as IONDRV (score 21000 > 20000). Without
bigsurf-display=2 its probe declines and IONDRV keeps GFX0, so an installed kit is inert until the owner applies
tools/stage-display.py boot-args --mode ram-early-fb (H2) or ram-early-fb-xe (H3).

  prepare --validation V --output O [--build B] [--name N]
        host only: check a tools/test-display.py candidate (framebuffer bundle, build variant `adopt`; the
        prepare-display-kit.py DK-VALIDATION/-BUILD/-BUNDLE-*/-MACHO checks) and write an AuxKC kit:
        O/BigSurfDisplay.kext and O/manifest.json. Never contacts the Surface.
  --profile accel|audio prepare --build B --output O [--name N]
        host only: the same kit from a tools/build-accel.py build, or from a tools/build-audio.py --variant auxkc
        build (Audio A4 #857: it links IOAudioFamily; build.json's variant, libraries, binary and source hashes)
  install KIT --output E [--dry-run]     stage, sign, kmutil load -p, record (needs the lease; the everyday boot
                                         is fine, and the reboot after it loads the build)
  uninstall KIT --output E [--from-backup] [--dry-run]
                                         remove the bundle, rebuild the AuxKC without it, record (the everyday boot
                                         as well; the running kext stays until the reboot)
  status KIT --output E [--dry-run]      the before/after record only

An operator agent runs install/uninstall/status from the host over ssh (tools/stage-xe.py SshTransport; root
through `sudo -S` with private/surface-access.json's password, never on the command line). One evidence directory
per run (E: commands.jsonl, raw/, record.json, summary.txt). --dry-run prints the exact command sequence and contacts
nothing. Every run first checks, read-only and without kmutil (none of these can be forced):
  AUX-LEASE          the Surface lease is held by --lease-holder (default C for display, D for accel and audio)
  AUX-NO-MEASUREMENT no measurement is live: no dtrace, ktrace, fbwrite, cfgread, draw or tools/issue36 session.sh
                     process. kmutil load starts kexts, which re-runs IOKit matching (below), and
                     tools/test-gpu-xe.py CONFIG_READERS lists kmutil among the processes that read 00:02.0
                     configuration space or force re-matching: either would land in a running trace
  AUX-NO-XE-STAGE    BigSurfXe is not in the middle of an operation on the GPU. Its BigSurfXeState is none of:
                       running:N      stage N is programming the GPU, as in the first seconds of a boot with
                                      bigsurf-accel-boot=1
                       gated:N        a staged test holds it between two stages
                       quarantined:.. until the reboot: its watchdog gave up on a stage whose worker may still
                                      sit in a 00:02.0 configuration cycle or an MMIO loop, or a failed handback
                                      left the hardware in an unknown state (StageMachine.cpp)
                       suspending, resuming   a power transition is in flight
                     kmutil's kext starts and the IOKit re-matching they cause would otherwise run during that
                     operation, or inside the staged test's readings. Every other state passes: no BigSurfXe,
                     armed-idle, released, released-held, open, suspended, and failed or guarded, so a fix can be
                     installed in the boot whose xe failed. A state that cannot be read is refused: the guard
                     then cannot tell that nothing is in flight
  AUX-NO-CONFIG-READER no other kmutil/kextload/kextutil/kextcache/system_profiler is running
  AUX-NOT-PENDING    install only: no copy of ours waits in /Library/StagedExtensions (an approval request is
                     already open; a second kmutil load would only repeat it)
No guard looks at the boot-args: every action runs in the everyday boot, where the kexts of this collection are
loaded, org.bigsurf.Display drives the panel and BigSurfXe is `open`. What makes that safe (macOS build 25G241):
  - kmutil load cannot change a running kext. XNU maps one Auxiliary KC per boot (OSKext::loadKCFileSet refuses a
    second) and OSKext::load returns at once for an identifier that is loaded (refs/xnu libkern/c++/OSKext.cpp). For
    a bundle whose build is not the booted collection's, kmutil writes the new collection, prints "Loading
    extension(s): <id> requires a reboot" and exits 28; the bundle's loaded UUID and address stay as they were.
    uninstall's kmutil clear-staging and kmutil create -n aux write files only and ask the kernel for nothing.
  - kmutil load also starts every kext of the booted collection that is not loaded yet and is unchanged in the new
    one: the two HighPoint kexts macOS ships in /Library/Extensions, and one of ours when nothing matched it in
    this boot. IOService::probeCandidates (refs/xnu iokit/Kernel/IOService.cpp) does not probe a kext driver on a
    provider whose match category already has a client, so a kext started this way cannot take GFX0 from the
    running framebuffer or accelerator.
  - A configuration read of 00:02.0 stalled (40-600 ms, then a TLB-flush timeout panic, #36) only while another
    CPU wrote the firmware framebuffer in stolen memory through BAR2. org.bigsurf.DisplayEarly moves the scanout to
    system RAM (bigsurf-ram=3) before IONDRVFramebuffer starts, so the read completes in microseconds with
    BigSurfXe open.
An uninstall of org.bigsurf.Display or org.bigsurf.Accel leaves the running session as it is and changes the next
boot: boot-args that still arm the removed kext then find none (IONDRVFramebuffer takes GFX0).
Record (before and after; recorded, never decided on alone): kmutil showloaded --collection aux (loaded, and
--show unloaded), kmutil inspect of the AuxKC, its SHA-256, the installed bundle's file hashes, owner and
codesign -dvvv (CDHash), /Library/StagedExtensions, csr-active-config with csrutil status, kern.bootargs with the
NVRAM boot-args, and the KextPolicy rows for org.bigsurf.Display.

install (route of IrisXe-macOS's manager, refs/irisxe-macos/DESIGN.md:677 "kmutil load -p on each changed kext
(rebuilds only the auxiliary collection)"; root:wheel and the .new rename as refs/wtlintelgfx/tools/install.sh;
ad-hoc signing with codesign): copy the kit to
/Users/Shared/bigsurf-auxkc/incoming/<kit> (no sudo) and verify it; back up the AuxKC to /Library/BigSurf/auxkc-backup/<stamp>/; ditto to
/Library/Extensions/BigSurfDisplay.kext.new, chown -R root:wheel, chmod -R 755, codesign --force --sign -, rename
into place; kmutil load -p. Outcome:
  aux-rebuilt        the AuxKC now lists org.bigsurf.Display: reboot to load it (exit 0)
  pending-approval   it does not, and kmutil asked for approval or the bundle waits in StagedExtensions: the
                     usual case at csr 0x7f (0x200 unset). The tool stops with the owner's instruction (System
                     Settings > Privacy & Security, allow the blocked software, restart) and exits 4. It never
                     repeats the load; `status` after the owner's restart shows whether it took (exit 4 again
                     while still pending)
  failed             neither (exit 1); the record holds kmutil's output
uninstall (rollback; refs/wtlintelgfx/tools/install.sh XEGFX_MODE=uninstall): rm the bundle, kmutil
clear-staging, then kmutil create -n aux --volume-root / --allow-missing-kdk [--kernel
/System/Library/Kernels/kernel] -B <Boot KC> -S <System KC> --repository /Library/Extensions -A <AuxKC>.bigsurf-new -z
(WTLIntelGfx's command); the new collection must not list org.bigsurf.Display and must keep every other
non-Apple bundle of the old one, then it replaces the AuxKC. --from-backup instead copies the newest
/Library/BigSurf/auxkc-backup/*/AuxiliaryKernelExtensions.kc (the one install saved) through the same checks.
Reboot afterwards. Predecessors: NullMoth-Xe (refs/nullmoth-xe/README.md:262-266, NullMoth-Xe/README.md:261),
IrisXe-macOS (refs/irisxe-macos/README.md:146-147), WTLIntelGfx (refs/wtlintelgfx/README.md:188).
Exit codes: 0 done, 1 failed, 2 bad arguments or kit, 3 refused by a guard, 4 waiting for the owner's approval.
"""
import argparse
from datetime import datetime, timezone
import hashlib
import json
from pathlib import Path
import plistlib
import re
import runpy
import shlex
import shutil
import sys
import time

ROOT = Path(__file__).resolve().parents[1]
ACCESS = ROOT / 'private/surface-access.json'
TOOL = 'tools/stage-auxkc.py'
BUNDLE_ID = 'org.bigsurf.Display'
BUNDLE = 'BigSurfDisplay.kext'
EXECUTABLE = 'BigSurfDisplay'
EXT = '/Library/Extensions'
TARGET = f'{EXT}/{BUNDLE}'
AUX_KC = '/Library/KernelCollections/AuxiliaryKernelExtensions.kc'
BOOT_KC = '/System/Library/KernelCollections/BootKernelExtensions.kc'
SYSTEM_KC = '/System/Library/KernelCollections/SystemKernelExtensions.kc'
KERNEL = '/System/Library/Kernels/kernel'
NEW_KC = AUX_KC + '.bigsurf-new'
STAGED = f'/Library/StagedExtensions{TARGET}'
BACKUPS = '/Library/BigSurf/auxkc-backup'
STAGING = '/Users/Shared/bigsurf-auxkc/incoming'   # beside the lease file; no $HOME under sudo
KEXT_POLICY = '/var/db/SystemPolicyConfiguration/KextPolicy'
LEASE = '/Users/Shared/bigsurf-lease.json'    # tools/surface.py LEASE
CSR_UNAPPROVED = 0x200                         # CSR_ALLOW_UNAPPROVED_KEXTS
ABSENT = 'bigsurf-auxkc-absent'
# #36: processes of a live measurement (tools/issue36/session.sh starts dtrace, ktrace, fbwrite, cfgread, draw).
MEASUREMENT = ('dtrace', 'ktrace', 'fbwrite', 'cfgread', 'draw')
MEASUREMENT_SCRIPTS = ('session.sh',)
# tools/test-gpu-xe.py CONFIG_READERS without ioreg (this tool's own reads are ioreg and run one at a time).
CONFIG_READERS = ('kmutil', 'kextload', 'kextunload', 'kextutil', 'kextcache', 'system_profiler',
                  'SystemInformation', 'System Information')
# BigSurfXeState kinds (the text before any ':'; kexts/BigSurfXe/glue/core/StageMachine.cpp formatState) in which
# BigSurfXe is in the middle of an operation on the GPU; AUX-NO-XE-STAGE in the header says what each one is.
XE_BUSY = ('running', 'gated', 'quarantined', 'suspending', 'resuming')
XE_UNREADABLE = '<unreadable>'
APPROVAL_RE = re.compile(r'approv|not allowed|blocked|privacy|user consent|consent|authoriz', re.I)
ID_RE = re.compile(r'(?:^|\s)([A-Za-z][A-Za-z0-9-]*(?:\.[A-Za-z0-9_-]+){2,})(?=\s|\(|$)')
EXIT = {'done': 0, 'failed': 1, 'refused': 3, 'pending': 4}
OWNER_APPROVAL = (
    'Owner, at the Surface: System Settings > Privacy & Security, scroll to the message that system software '
    '(BigSurfDisplay, org.bigsurf.Display) was blocked, click Allow, authenticate, then accept the restart '
    '(macOS rebuilds the Auxiliary KC itself). The agent then runs `stage-auxkc.py status KIT` after the boot; it '
    'does not repeat the install. Alternative (decision D2): csr-active-config 0x27f through OpenCore, then no '
    'approval is asked for.')


# Profiles are fixed by the tool, never supplied as paths or commands by a kit.
from types import MappingProxyType
PROFILES = MappingProxyType({
    'display': MappingProxyType({'bundle_id': 'org.bigsurf.Display', 'bundle': 'BigSurfDisplay.kext',
                                  'executable': 'BigSurfDisplay'}),
    'accel': MappingProxyType({'bundle_id': 'org.bigsurf.Accel', 'bundle': 'BigSurfAccel.kext',
                                'executable': 'BigSurfAccel'}),
    # Audio A4 (#857): the auxkc build of tools/build-audio.py (it links IOAudioFamily)
    'audio': MappingProxyType({'bundle_id': 'org.bigsurf.Audio', 'bundle': 'BigSurfAudio.kext',
                                'executable': 'BigSurfAudio'}),
})
IOAUDIO = 'com.apple.iokit.IOAudioFamily'
ACTIVE_PROFILE = 'display'


DISPLAY_OWNER_APPROVAL = OWNER_APPROVAL


class AuxError(RuntimeError):
    """A refused argument or a kit that does not verify (exit 2)."""


def sha256(data):
    return hashlib.sha256(data).hexdigest()


_LIBS = {}


def lib(name):
    """tools/<name> as a library (prepare-display-kit.py checks, stage-xe.py transport)."""
    if name not in _LIBS:
        _LIBS[name] = runpy.run_path(str(ROOT / 'tools' / name))
    return _LIBS[name]


# ---------------------------------------------------------------------------
# Kit (host only)

def tree_hashes(root):
    out = {}
    for path in sorted(Path(root).rglob('*')):
        rel = path.relative_to(root).as_posix()
        if path.is_symlink():
            raise AuxError(f'symlink in {root}: {rel}')
        if path.is_file():
            out[rel] = sha256(path.read_bytes())
    return out


def prepare_accel(build, output, name=None):
    build = Path(build).resolve()
    if build.is_file(): build = build.parent
    record_path = build / 'build.json'
    record = json.loads(record_path.read_text())
    if record.get('pass') is not True or record.get('bundle_id') != BUNDLE_ID or not record.get('verdicts') or any(
            row.get('pass') is not True for row in record['verdicts']):
        raise AuxError('Accel build must have all passing verdicts')
    required = {'inputs', 'plist', 'headless', 'compile', 'link', 'arch', 'audit', 'kmutil'}
    if not required <= {v.get('check') for v in record['verdicts']}:
        raise AuxError('Accel build record is missing required verdicts')
    source_root = ROOT / 'kexts/BigSurfAccel'
    if not record.get('sources') or any(not (source_root / name).is_file() or sha256((source_root / name).read_bytes()) != value
                                         for name, value in record['sources'].items()):
        raise AuxError('Accel sources differ from build record')
    shared_root = ROOT / 'kexts/BigSurfXe/glue/core'
    shared = record.get('shared_sources', {})
    if set(shared) != {'DrmClientCore.cpp', 'DrmClientCore.hpp', 'Core.hpp'} or any(
            sha256((shared_root / name).read_bytes()) != value for name, value in shared.items()):
        raise AuxError('shared DRM core differs from build record')
    bundle = build / BUNDLE
    binary = bundle / 'Contents/MacOS' / EXECUTABLE
    info = plistlib.loads((bundle / 'Contents/Info.plist').read_bytes())
    if info.get('CFBundleIdentifier') != BUNDLE_ID or info.get('CFBundleExecutable') != EXECUTABLE:
        raise AuxError('Accel bundle identity mismatch')
    if sha256(binary.read_bytes()) != record.get('binary_sha256'):
        raise AuxError('Accel binary differs from build record')
    output = Path(output).resolve()
    name = name or output.name
    if not re.fullmatch(r'[A-Za-z0-9_-]+', name) or output.exists() or output == build or output.is_relative_to(build):
        raise AuxError('invalid kit name, output exists, or output lies inside build')
    files = tree_hashes(bundle)
    output.mkdir(parents=True)
    shutil.copytree(bundle, output / BUNDLE)
    if tree_hashes(output / BUNDLE) != files:
        raise AuxError('bundle changed while copying')
    manifest = {'schema': 1, 'tool': TOOL, 'profile': ACTIVE_PROFILE, 'name': name, 'bundle': BUNDLE,
                'bundle_id': BUNDLE_ID, 'files': files, 'binary_sha256': record['binary_sha256'],
                'info_plist_sha256': files['Contents/Info.plist'],
                'build': {'build_json': str(record_path), 'build_json_sha256': sha256(record_path.read_bytes())},
                'install': {'target': TARGET, 'owner': 'root:wheel', 'mode': '755'},
                'hardware_qualified': False, 'surface_accessed': False}
    (output / 'manifest.json').write_text(json.dumps(manifest, indent=2) + '\n')
    return manifest


def prepare_audio(build, output, name=None):
    """Check a tools/build-audio.py --variant auxkc build (its build.json: the variant, the libraries with
    IOAudioFamily, the binary and every source file's hash) and write the AuxKC kit; returns the manifest."""
    build = Path(build).resolve()
    if build.is_file(): build = build.parent
    record_path = build / 'build.json'
    try:
        record = json.loads(record_path.read_text())
    except (OSError, ValueError) as error:
        raise AuxError(f'{record_path}: no readable build record ({error})') from None
    if record.get('variant') != 'auxkc' or IOAUDIO not in (record.get('libraries') or {}):
        raise AuxError(f'Audio build is not the auxkc variant (variant {record.get("variant")!r}); the esp variant '
                       'goes on the ESP (tools/bigsurf.py install audio)')
    sources = record.get('sources') or {}
    if not sources or any(not (ROOT / rel).is_file() or sha256((ROOT / rel).read_bytes()) != value
                          for rel, value in sources.items()):
        raise AuxError('Audio sources differ from build record')
    bundle = build / BUNDLE
    binary = bundle / 'Contents/MacOS' / EXECUTABLE
    try:
        info = plistlib.loads((bundle / 'Contents/Info.plist').read_bytes())
        data = binary.read_bytes()
    except (OSError, plistlib.InvalidFileException) as error:
        raise AuxError(f'Audio bundle unreadable: {error}') from None
    if info.get('CFBundleIdentifier') != BUNDLE_ID or info.get('CFBundleExecutable') != EXECUTABLE:
        raise AuxError('Audio bundle identity mismatch')
    if (info.get('OSBundleLibraries') or {}) != record['libraries']:
        raise AuxError('Audio Info.plist libraries differ from build record')
    if sha256(data) != record.get('binary_sha256'):
        raise AuxError('Audio binary differs from build record')
    output = Path(output).resolve()
    name = name or output.name
    if not re.fullmatch(r'[A-Za-z0-9_-]+', name) or output.exists() or output == build or output.is_relative_to(build):
        raise AuxError('invalid kit name, output exists, or output lies inside build')
    files = tree_hashes(bundle)
    output.mkdir(parents=True)
    shutil.copytree(bundle, output / BUNDLE)
    if tree_hashes(output / BUNDLE) != files:
        raise AuxError('bundle changed while copying')
    manifest = {'schema': 1, 'tool': TOOL, 'profile': ACTIVE_PROFILE, 'name': name, 'issue': 857, 'bundle': BUNDLE,
                'bundle_id': BUNDLE_ID, 'files': files, 'binary_sha256': record['binary_sha256'],
                'info_plist_sha256': files['Contents/Info.plist'],
                'build': {'build_json': str(record_path), 'build_json_sha256': sha256(record_path.read_bytes())},
                'install': {'target': TARGET, 'owner': 'root:wheel', 'mode': '755'},
                'hardware_qualified': False, 'surface_accessed': False}
    (output / 'manifest.json').write_text(json.dumps(manifest, indent=2) + '\n')
    return manifest


def prepare(validation, output, build=None, name=None):
    """Check a test-display.py framebuffer candidate and write the AuxKC kit; returns the manifest."""
    prep = lib('prepare-display-kit.py')
    output = Path(output).resolve()
    if output.exists():
        raise AuxError(f'output must not exist: {output}')
    name = name or output.name
    if not prep['NAME_RE'].match(name):
        raise AuxError('name: letters, digits, underscores and hyphens')
    spec = prep['BUNDLES']['framebuffer']
    try:
        report, report_path = prep['load_validation'](validation)
        info, build_json = prep['load_build'](build if build is not None else Path(validation) / spec['candidate'])
    except prep['KitError'] as error:
        raise AuxError(str(error)) from None
    bundle = build_json.parent / BUNDLE
    for root in (bundle.resolve(), build_json.parent, report_path.parent):
        if output == root or output.is_relative_to(root) or root.is_relative_to(output):
            raise AuxError('output must be separate from the validation and the build')
    executable = bundle / 'Contents/MacOS' / EXECUTABLE
    binary = executable.read_bytes() if executable.is_file() else b''
    checks = prep['check_inputs'](report, info, build_json, sha256(binary), variant='auxkc',
                                  kind={'bundle': 'framebuffer', 'builds': ('adopt',)})
    bundle_checks, files = prep['check_bundle'](bundle, 'framebuffer')
    checks += bundle_checks
    failed = [c for c in checks if not c['pass']]
    if failed:
        raise AuxError('refused: ' + json.dumps(failed, indent=1, default=str))
    plist = plistlib.loads((bundle / 'Contents/Info.plist').read_bytes())
    personality = next(iter(plist['IOKitPersonalities'].values()))
    output.mkdir(parents=True)
    shutil.copytree(bundle, output / BUNDLE)
    if tree_hashes(output / BUNDLE) != files:
        raise AuxError('bundle changed while copying')
    manifest = {
        'schema': 1, 'tool': TOOL, 'created_utc': datetime.now(timezone.utc).isoformat(), 'name': name,
        'issue': 44, 'bundle': BUNDLE, 'bundle_id': BUNDLE_ID, 'files': files,
        'binary_sha256': sha256(binary), 'info_plist_sha256': files['Contents/Info.plist'],
        'personality': {k: personality.get(k) for k in ('IOClass', 'IOMatchCategory', 'IOProbeScore',
                                                         'IOPCIPrimaryMatch', 'IOPCISecondaryMatch')},
        'validation': {'report': str(report_path), 'report_sha256': sha256(report_path.read_bytes()),
                       'offline_verdict': report.get('offline_verdict'), 'counts': report.get('counts'),
                       'head': report.get('head')},
        'build': {'build_json': str(build_json), 'build_json_sha256': sha256(build_json.read_bytes()),
                  'variant': info.get('variant'), 'bundle': str(bundle.resolve())},
        'checks': checks,
        'install': {'target': TARGET, 'owner': 'root:wheel', 'mode': '755', 'signing': 'codesign --force --sign -',
                    'note': 'signed on the Surface: the installed Mach-O differs from binary_sha256 by the ad-hoc '
                            'signature; Info.plist stays identical'},
        'boot_modes': {'H1': 'ram-early (inert: probe declines without bigsurf-display=2)',
                       'H2': 'ram-early-fb', 'H3': 'ram-early-fb-xe --tlbto keep|drop'},
        'hardware_qualified': False, 'surface_accessed': False,
    }
    (output / 'manifest.json').write_text(json.dumps(manifest, indent=2, default=str) + '\n')
    return manifest


def verify_kit(kit):
    kit = Path(kit).resolve()
    path = kit / 'manifest.json'
    if not path.is_file():
        raise AuxError(f'{kit} has no manifest.json (not a {TOOL} kit)')
    manifest = json.loads(path.read_text())
    if manifest.get('tool') != TOOL or manifest.get('schema') != 1 or manifest.get('bundle_id') != BUNDLE_ID or manifest.get('profile', 'display') != ACTIVE_PROFILE:
        raise AuxError(f'{path} is not a {TOOL} schema 1 manifest for {BUNDLE_ID}')
    now = tree_hashes(kit / BUNDLE) if (kit / BUNDLE).is_dir() else {}
    if now != manifest.get('files'):
        raise AuxError(f'{kit / BUNDLE} differs from its manifest')
    return kit, manifest


# ---------------------------------------------------------------------------
# Parsers of the remote output

def processes_live(text):
    """(measurement, readers): the command lines of ps output TEXT that are a live measurement (MEASUREMENT,
    MEASUREMENT_SCRIPTS) and those that are another kext tool or system_profiler (CONFIG_READERS)."""
    measurement, readers = [], []
    for line in text.splitlines():
        args = line.split()
        if not args or 'bigsurf-auxkc-ps' in line:
            continue
        exe = args[0].rsplit('/', 1)[-1]
        if exe in MEASUREMENT or any(a.rsplit('/', 1)[-1] in MEASUREMENT_SCRIPTS for a in args[:3]):
            measurement.append(line.strip())
        elif exe in CONFIG_READERS or any(line.strip().endswith('/' + r) for r in CONFIG_READERS):
            readers.append(line.strip())
    return measurement, readers


def xe_state(data):
    """BigSurfXeState of the BigSurfXe service (ioreg -a), None without one; XE_UNREADABLE on bad output."""
    if not data.strip():
        return None
    try:
        root = plistlib.loads(data)
    except Exception:  # plistlib raises several types on bad input
        return XE_UNREADABLE
    entries = root if isinstance(root, list) else [root]
    states = [e.get('BigSurfXeState') for e in entries if isinstance(e, dict)]
    return states[0] if len(states) == 1 and isinstance(states[0], str) else XE_UNREADABLE


def xe_settled(state):
    """AUX-NO-XE-STAGE over an xe_state() value: True unless BigSurfXe is busy (XE_BUSY) or the state could not be
    read."""
    return state != XE_UNREADABLE and (state or '').split(':', 1)[0] not in XE_BUSY


def csr_value(text):
    """csr-active-config from `nvram csr-active-config` (%xx escapes or raw bytes, little endian), or None."""
    match = re.search(r'csr-active-config\s+(\S+)', text)
    if not match:
        return None
    raw, out, i = match.group(1), bytearray(), 0
    while i < len(raw):
        if raw[i] == '%' and re.fullmatch(r'[0-9a-fA-F]{2}', raw[i + 1:i + 3]):
            out.append(int(raw[i + 1:i + 3], 16))
            i += 3
        else:
            out.append(ord(raw[i]) & 0xff)
            i += 1
    return int.from_bytes(bytes(out[:4]), 'little') if out else None


def bundle_ids(text):
    """Bundle identifiers named in kmutil output (inspect/showloaded), in order, without repeats."""
    seen = []
    for line in text.splitlines():
        for match in ID_RE.finditer(line):
            if match.group(1) not in seen:
                seen.append(match.group(1))
    return seen


def third_party(ids):
    return [i for i in ids if not i.startswith('com.apple.') and i != BUNDLE_ID]


def remote_hashes(text):
    """`find . -type f -exec shasum -a 256` output -> {path: sha256}; None when the bundle is absent."""
    if text.strip().startswith(ABSENT):
        return None
    out = {}
    for line in text.splitlines():
        digest, _, name = line.partition('  ')
        if re.fullmatch(r'[0-9a-f]{64}', digest) and name.startswith('./'):
            out[name[2:]] = digest
    return out


def macho_uuid(data):
    """LC_UUID of a thin 64-bit little-endian Mach-O as 32 lowercase hex digits; None when there is none."""
    if len(data) < 32 or int.from_bytes(data[:4], 'little') != 0xFEEDFACF:
        return None
    pos = 32
    for _ in range(int.from_bytes(data[16:20], 'little')):
        if pos + 8 > len(data):
            return None
        cmd, size = int.from_bytes(data[pos:pos + 4], 'little'), int.from_bytes(data[pos + 4:pos + 8], 'little')
        if cmd == 0x1b and size >= 24 and pos + 24 <= len(data):
            return data[pos + 8:pos + 24].hex()
        if size < 8:
            return None
        pos += size
    return None


def inspect_uuid(text):
    """The UUID `kmutil inspect` prints on the line of our bundle (32 lowercase hex digits); None when absent."""
    for line in text.splitlines():
        if BUNDLE_ID in line.split():
            match = re.search(r'\b([0-9A-Fa-f]{8}-?[0-9A-Fa-f]{4}-?[0-9A-Fa-f]{4}-?[0-9A-Fa-f]{4}-?[0-9A-Fa-f]{12})\b',
                              line.split(BUNDLE_ID, 1)[1])
            if match:
                return match.group(1).replace('-', '').lower()
    return None


def cdhash(text):
    match = re.search(r'^CDHash=([0-9a-f]+)', text, re.M)
    return match.group(1) if match else None


# ---------------------------------------------------------------------------
# Commands

def q(path):
    return shlex.quote(path)


def bundle_hash_command(path=TARGET):
    return (f'if [ -d {q(path)} ]; then cd {q(path)} && find . -type f -exec shasum -a 256 {{}} + | sort -k 2; '
            f'stat -f "owner %Su:%Sg %Lp" {q(path)}; else echo {ABSENT}; fi')


GUARDS = {
    'lease': f'cat {LEASE} 2>/dev/null || true',
    'processes': 'ps -axww -o args= # bigsurf-auxkc-ps',
    'xe-service': 'ioreg -a -r -c BigSurfXe -d 1',
    'staged': f'ls -ld {q(STAGED)} 2>/dev/null || echo {ABSENT}',
}
RECORD = {
    'csr': 'nvram csr-active-config 2>&1 || true; csrutil status 2>&1 || true',
    'boot-args': None,   # tools/stage-xe.py BOOT_ARGS_COMMAND
    'extensions': f'ls -l {EXT} 2>&1',
    'staged': GUARDS['staged'],
    'bundle': bundle_hash_command(),
    'codesign': f'[ -d {q(TARGET)} ] && codesign -dvvv {q(TARGET)} 2>&1 || echo {ABSENT}',
    'aux-kc': f'shasum -a 256 {q(AUX_KC)} 2>&1; ls -l {q(AUX_KC)} 2>&1',
    'aux-loaded': 'kmutil showloaded --collection aux 2>&1 || true',
    'aux-unloaded': 'kmutil showloaded --collection aux --show unloaded 2>&1 || true',
    'aux-inspect': f'kmutil inspect -a x86_64 -A {q(AUX_KC)} 2>&1 || true',
}
POLICY = (f"sudo -S -p '' sqlite3 -readonly {KEXT_POLICY} "
          + q(f"select 'policy', team_id, bundle_id, allowed, developer_name, flags from kext_policy where "
              f"bundle_id='{BUNDLE_ID}'; select 'history', path, team_id, bundle_id, flags, cdhash from "
              f"kext_load_history_v3 where bundle_id='{BUNDLE_ID}';") + ' 2>&1 || true')


def sudo_sh(script):
    return f"sudo -S -p '' /bin/sh -c {q(script)}"


def install_commands(kit_name, stamp, no_authorization=False):
    stage = q(f'{STAGING}/{kit_name}')
    bundle = q(f'{STAGING}/{kit_name}/{BUNDLE}')
    backup = f'{BACKUPS}/{stamp}'
    place = 'set -e; ' + ' && '.join([
        f'mkdir -p {q(backup)}',
        f'if [ -f {q(AUX_KC)} ]; then cp -p {q(AUX_KC)} {q(backup)}/; fi',
        f'rm -rf {q(TARGET)}.new', f'ditto {q(f"{STAGING}/{kit_name}/{BUNDLE}")} {q(TARGET)}.new',
        f'chown -R root:wheel {q(TARGET)}.new', f'chmod -R 755 {q(TARGET)}.new',
        f'codesign --force --sign - {q(TARGET)}.new', f'rm -rf {q(TARGET)}', f'mv {q(TARGET)}.new {q(TARGET)}',
        f'codesign --verify --verbose {q(TARGET)}'])
    return {
        # kit_tar(kit / BUNDLE) holds Contents/...: extract it into the bundle directory staged-hashes reads.
        'unpack': (f'umask 022 && rm -rf {stage} && mkdir -p {bundle} && tar -xf - -C {bundle}', False),
        'staged-hashes': (bundle_hash_command(f'{STAGING}/{kit_name}/{BUNDLE}'), False),
        'place': (sudo_sh(place), True),
        'load': (sudo_sh((f'kmutil load --no-authorization --bundle-path {q(TARGET)}'
                         if no_authorization else f'kmutil load -p {q(TARGET)}') + ' 2>&1'), True),
    }


def rebuild_command(from_backup=False):
    if from_backup:
        build = (f'B=$(ls -1d {BACKUPS}/*/ 2>/dev/null | sort | tail -1); [ -n "$B" ] && '
                 f'[ -f "$B"AuxiliaryKernelExtensions.kc ] && cp -p "$B"AuxiliaryKernelExtensions.kc {q(NEW_KC)}')
    else:
        build = (f'K=--allow-missing-kdk; [ -f {KERNEL} ] && K="$K --kernel {KERNEL}"; '
                 f'kmutil create -n aux --volume-root / $K -B {BOOT_KC} -S {SYSTEM_KC} --repository {EXT} '
                 f'-A {q(NEW_KC)} -z 2>&1')
    return sudo_sh(f'rm -f {q(NEW_KC)}; {build}')


UNINSTALL = {
    'remove': (sudo_sh(f'rm -rf {q(TARGET)} {q(TARGET)}.new; kmutil clear-staging 2>&1 || true'), True),
    'inspect-new': (f'kmutil inspect -a x86_64 -A {q(NEW_KC)} 2>&1', False),
    'replace': (sudo_sh(f'mv -f {q(NEW_KC)} {q(AUX_KC)}'), True),
    'discard': (sudo_sh(f'rm -f {q(NEW_KC)}'), True),
}


def plan(action, kit_name, stamp='<stamp>', from_backup=False, no_authorization=False):
    """The exact remote command sequence of `action` (dry run); decisions in between are noted."""
    boot = lib('stage-xe.py')['BOOT_ARGS_COMMAND']   # RECORD['boot-args']
    steps = [('guard', k, v, False) for k, v in GUARDS.items()
             if action == 'install' or k != 'staged']
    steps += [('before', k, v or boot, False) for k, v in RECORD.items()] + [('before', 'kext-policy', POLICY, True)]
    if action == 'install':
        if ACTIVE_PROFILE == 'audio':
            steps.append(('before', 'audio-origin', 'kmutil showloaded --list-only', False))
        cmds = install_commands(kit_name, stamp, no_authorization=no_authorization)
        steps += [('install', k, v[0], v[1]) for k, v in cmds.items()]
    elif action == 'uninstall':
        steps += [('uninstall', 'remove', *UNINSTALL['remove'])]
        if ACTIVE_PROFILE != 'display':
            steps += [('uninstall', 'verify-staged-removed',
                       sudo_sh(f'test ! -e {q(STAGED)} && test ! -L {q(STAGED)}'), True)]
        steps += [('uninstall', 'rebuild', rebuild_command(from_backup), True),
                  ('uninstall', 'inspect-new', *UNINSTALL['inspect-new']),
                  ('uninstall', 'replace (only when the new KC lacks ours and keeps the rest; else discard)',
                   *UNINSTALL['replace'])]
    if action != 'status':
        steps += [('after', k, v or boot, False) for k, v in RECORD.items()] + [('after', 'kext-policy', POLICY, True)]
    if action == 'uninstall' and ACTIVE_PROFILE != 'display':
        steps += [('uninstall', 'verify-staged-final',
                   sudo_sh(f'test ! -e {q(STAGED)} && test ! -L {q(STAGED)}'), True)]
    return steps


# ---------------------------------------------------------------------------
# Remote run

class Run:
    def __init__(self, output, transport, lease_holder='C'):
        self.output, self.t, self.lease_holder = Path(output), transport, lease_holder
        self.raw = self.output / 'raw'
        self.raw.mkdir(parents=True)
        self.count = 0
        self.record = {'schema': 1, 'tool': TOOL, 'host': getattr(transport, 'host', None), 'steps': []}

    def run(self, phase, label, command, sudo=False, data=None, timeout=600):
        if sudo:
            password = getattr(self.t, 'sudo_password', None)
            if not password:
                raise AuxError('sudo needs sudo_password in private/surface-access.json')
            data = (password + '\n').encode() + (data or b'')
        started = time.monotonic()
        result = self.t.run(command, data=data, timeout=timeout, secret=sudo)
        self.count += 1
        out = (result.stdout or b'') + ((b'\n[stderr]\n' + result.stderr) if result.stderr else b'')
        (self.raw / f'{self.count:03d}-{phase}-{label}.out').write_bytes(out)
        with open(self.output / 'commands.jsonl', 'a') as stream:
            stream.write(json.dumps({'phase': phase, 'label': label, 'command': command,
                                     'stdin': '<sudo password>' if sudo else (f'<{len(data)} bytes>' if data else None),
                                     'exit': result.returncode, 'seconds': round(time.monotonic() - started, 3),
                                     'stdout_bytes': len(result.stdout or b'')}) + '\n')
        self.record['steps'].append({'phase': phase, 'label': label, 'exit': result.returncode})
        return result.returncode, (result.stdout or b'').decode(errors='replace') + \
            (result.stderr or b'').decode(errors='replace')

    def guards(self, action, xe_stage=True):
        """The read-only guards of ACTION, as the header lists them; none runs kmutil or sudo. xe_stage=False leaves
        out AUX-NO-XE-STAGE, for tools/stage-metal-plugin.py: a Metal userland install runs no kmutil, so it
        starts no kext while BigSurfXe is busy."""
        checks = []

        def add(name, ok, value, rule):
            checks.append({'check': name, 'pass': bool(ok), 'value': value, 'rule': rule})

        _, lease = self.run('guard', 'lease', GUARDS['lease'])
        try:
            holder = json.loads(lease).get('holder') if lease.strip() else None
        except ValueError:
            holder = '<unreadable>'
        add('AUX-LEASE', holder == self.lease_holder, holder, f'the lease is held by {self.lease_holder}')
        _, ps = self.run('guard', 'processes', GUARDS['processes'])
        measurement, readers = processes_live(ps)
        add('AUX-NO-MEASUREMENT', not measurement, measurement,
            'no measurement live (kmutil load starts kexts and re-runs IOKit matching)')
        if xe_stage:
            _, xe = self.run('guard', 'xe-service', GUARDS['xe-service'])
            state = xe_state(xe.encode())
            add('AUX-NO-XE-STAGE', xe_settled(state), state,
                'BigSurfXe is not running, gated, quarantined, suspending or resuming, and its state is readable')
        add('AUX-NO-CONFIG-READER', not readers, readers, 'no other kmutil/kext*/system_profiler running')
        if action == 'install':
            _, staged = self.run('guard', 'staged', GUARDS['staged'])
            add('AUX-NOT-PENDING', staged.strip().startswith(ABSENT), staged.strip(),
                'no copy of ours waits in /Library/StagedExtensions (an approval request is already open)')
        self.record['guards'] = checks
        return checks

    def snapshot(self, phase):
        out = {}
        for name, command in RECORD.items():
            out[name] = self.run(phase, name, command or lib('stage-xe.py')['BOOT_ARGS_COMMAND'])[1]
        out['kext-policy'] = self.run(phase, 'kext-policy', POLICY, sudo=True)[1]
        view = {'csr': csr_value(out['csr']), 'csrutil': next((l.strip() for l in out['csr'].splitlines()
                                                                if 'System Integrity' in l), None),
                'boot_args': out['boot-args'].split('\x01')[0].strip(),
                'bundle_files': remote_hashes(out['bundle']), 'cdhash': cdhash(out['codesign']),
                'owner': (re.search(r'^owner (\S+ \d+)', out['bundle'], re.M) or [None, None])[1],
                'staged': not out['staged'].strip().startswith(ABSENT),
                'aux_kc_sha256': (re.match(r'([0-9a-f]{64})\s', out['aux-kc']) or [None, None])[1],
                'aux_loaded': BUNDLE_ID in bundle_ids(out['aux-loaded']),
                'aux_unloaded': BUNDLE_ID in bundle_ids(out['aux-unloaded']),
                'aux_inspect_ids': bundle_ids(out['aux-inspect']),
                'aux_inspect_uuid': inspect_uuid(out['aux-inspect']),
                'policy_rows': [l for l in out['kext-policy'].splitlines() if BUNDLE_ID in l]}
        view['in_aux_kc'] = BUNDLE_ID in view['aux_inspect_ids']
        self.record[phase] = view
        (self.output / f'{phase}.json').write_text(json.dumps(view, indent=2) + '\n')
        return view


def finish(run, state, why, extra=None):
    run.record.update({'state': state, 'why': why, 'exit': EXIT[{'aux-rebuilt': 'done', 'removed': 'done',
                                                                    'recorded': 'done', 'pending-approval': 'pending',
                                                                    'refused': 'refused'}.get(state, 'failed')]})
    run.record.update(extra or {})
    run.record['evidence_sha256'] = {str(p.relative_to(run.output)): sha256(p.read_bytes())
                                     for p in sorted(run.output.rglob('*')) if p.is_file()}
    (run.output / 'record.json').write_text(json.dumps(run.record, indent=2, default=str) + '\n')
    lines = [f'stage-auxkc {run.record.get("action")} on {run.record["host"]} -> {run.output}',
             f'state={state} exit={run.record["exit"]}', why, '']
    lines += [f'  {"pass" if c["pass"] else "FAIL":4} {c["check"]:22} {json.dumps(c["value"], default=str)}'
              for c in run.record.get('guards', [])]
    for phase in ('before', 'after'):
        view = run.record.get(phase)
        if view:
            lines.append(f'{phase}: csr {view["csr"] if view["csr"] is None else hex(view["csr"])}, in AuxKC '
                         f'{view["in_aux_kc"]}, loaded {view["aux_loaded"]}, staged {view["staged"]}, cdhash '
                         f'{view["cdhash"]}, AuxKC {str(view["aux_kc_sha256"])[:16]}')
    (run.output / 'summary.txt').write_text('\n'.join(lines) + '\n')
    print('\n'.join(lines))
    return run.record['exit']


def operate(action, kit, output, transport, lease_holder='C', from_backup=False, stamp=None,
            no_authorization=False):
    """install / uninstall / status on the Surface; returns the exit code (EXIT) and writes the evidence."""
    kit, manifest = verify_kit(kit)
    output = Path(output)
    if output.exists():
        raise AuxError(f'output must not exist: {output}')
    run = Run(output, transport, lease_holder)
    run.record.update({'action': action, 'kit': str(kit), 'kit_name': manifest['name'],
                       'binary_sha256': manifest['binary_sha256'],
                       'no_authorization': no_authorization if action == 'install' else False})
    checks = run.guards(action)
    failed = [c['check'] for c in checks if not c['pass']]
    if failed:
        return finish(run, 'refused', 'refused by ' + ', '.join(failed) + '; nothing changed (no kmutil ran)')
    before = run.snapshot('before')
    if action == 'status':
        pending = before['staged'] and not before['in_aux_kc']
        return finish(run, 'pending-approval' if pending else 'recorded',
                      OWNER_APPROVAL if pending else 'recorded; nothing changed')
    if action == 'install':
        if ACTIVE_PROFILE == 'audio':
            code, listing = run.run('before', 'audio-origin', 'kmutil showloaded --list-only')
            if code or (BUNDLE_ID in bundle_ids(listing) and not before['aux_loaded']):
                return finish(run, 'refused', 'AUX-AUDIO-ORIGIN: could not exclude a running ESP Audio copy; '
                              'boot with ESP Audio disabled before staging the Auxiliary KC')
        return install(run, kit, manifest, before, stamp or datetime.now().strftime('%Y%m%dT%H%M%S'),
                       no_authorization=no_authorization)
    return uninstall(run, before, from_backup)


def install(run, kit, manifest, before, stamp, no_authorization=False):
    cmds = install_commands(manifest['name'], stamp, no_authorization=no_authorization)
    tar = lib('stage-xe.py')['kit_tar'](kit / BUNDLE)
    code, text = run.run('install', 'unpack', cmds['unpack'][0], data=tar)
    if code != 0:
        return finish(run, 'failed', f'unpack exit {code}: {text[-300:]}')
    _, text = run.run('install', 'staged-hashes', cmds['staged-hashes'][0])
    if remote_hashes(text) != manifest['files']:
        return finish(run, 'failed', 'the staged copy differs from the kit; nothing installed')
    code, text = run.run('install', 'place', cmds['place'][0], sudo=True)
    if code != 0:
        return finish(run, 'failed', f'placing the bundle failed (exit {code}): {text[-300:]}')
    code, load = run.run('install', 'load', cmds['load'][0], sudo=True, timeout=900)
    after = run.snapshot('after')
    files = after['bundle_files'] or {}
    extra = {'load_exit': code, 'load_output': load[-2000:], 'backup': f'{BACKUPS}/{stamp}',
             'installed_info_plist_matches': files.get('Contents/Info.plist') == manifest['info_plist_sha256'],
             'installed_owner': after['owner'],
             'csr_allows_unapproved': None if after['csr'] is None else bool(after['csr'] & CSR_UNAPPROVED)}
    if not extra['installed_info_plist_matches'] or after['owner'] != 'root:wheel 755':
        return finish(run, 'failed', 'the installed bundle is not the kit (Info.plist) or not root:wheel 755', extra)
    # #103: an update of an already collected bundle leaves the old one listed. The collection holds the kit's build
    # when the UUID kmutil inspect prints for our bundle is the Mach-O UUID of the kit binary (a signature does not
    # change it); an earlier install may already have rebuilt the AuxKC (its hash then does not change in this run).
    # Without a UUID on either side, fall back to: the collection changed, or did not hold ours before.
    kit_uuid = macho_uuid((kit / BUNDLE / 'Contents/MacOS' / EXECUTABLE).read_bytes())
    extra.update({'kit_uuid': kit_uuid, 'aux_inspect_uuid': after['aux_inspect_uuid']})
    if kit_uuid and after['aux_inspect_uuid']:
        holds_build = after['aux_inspect_uuid'] == kit_uuid
    else:
        holds_build = not before.get('in_aux_kc') or after['aux_kc_sha256'] != before.get('aux_kc_sha256')
    rebuilt = after['in_aux_kc'] and not APPROVAL_RE.search(load) and holds_build
    if rebuilt:
        return finish(run, 'aux-rebuilt', f'{BUNDLE_ID} is in the AuxKC (kmutil load exit {code}); reboot to load ' +
                                          ('it. Inert until bigsurf-display=2 (stage-display.py --mode ram-early-fb).' if ACTIVE_PROFILE == 'display'
                                           else 'it. The accelerator matches only while the D2 window is open.'
                                           if ACTIVE_PROFILE == 'accel' else
                                           'it. Inert without bigsurfaudio=N; bigsurfaudio=4 publishes the input device, '
                                           '7 and 8 the output and input device.'),
                      extra)
    if after['staged'] or APPROVAL_RE.search(load) or (extra['csr_allows_unapproved'] is False and code != 0):
        return finish(run, 'pending-approval', OWNER_APPROVAL, extra)
    return finish(run, 'failed', f'{BUNDLE_ID} is not in the AuxKC and no approval is pending (kmutil load exit '
                                 f'{code}); see raw/ and load_output', extra)


def uninstall(run, before, from_backup):
    code, text = run.run('uninstall', 'remove', UNINSTALL['remove'][0], sudo=True)
    if code != 0:
        return finish(run, 'failed', f'removing the bundle failed (exit {code}): {text[-300:]}')
    if ACTIVE_PROFILE != 'display':
        code, text = run.run('uninstall', 'verify-staged-removed',
                             sudo_sh(f'test ! -e {q(STAGED)} && test ! -L {q(STAGED)}'), sudo=True)
        if code != 0:
            return finish(run, 'failed', f'selected staged bundle remains or could not be checked (exit {code}): {text[-300:]}')
    code, text = run.run('uninstall', 'rebuild', rebuild_command(from_backup), sudo=True, timeout=1800)
    inspected, inspect = run.run('uninstall', 'inspect-new', UNINSTALL['inspect-new'][0])
    ids = bundle_ids(inspect)
    lost = [i for i in third_party(before['aux_inspect_ids']) if i not in ids]
    extra = {'rebuild_exit': code, 'rebuild_output': text[-2000:], 'new_ids': ids, 'lost': lost,
             'from_backup': from_backup}
    problems = []
    if code != 0:
        problems.append(f'rebuild exit {code}')
    if BUNDLE_ID in ids:
        problems.append(f'the new collection still lists {BUNDLE_ID}')
    if lost:
        problems.append('the new collection lost ' + ', '.join(lost))
    if inspected != 0:
        problems.append(f'the new collection could not be inspected (exit {inspected})')
    if problems:
        run.run('uninstall', 'discard', UNINSTALL['discard'][0], sudo=True)
        run.snapshot('after')
        return finish(run, 'failed', '; '.join(problems) + '; the AuxKC is unchanged (the bundle is removed: '
                      'rerun uninstall, or uninstall --from-backup)', extra)
    code, text = run.run('uninstall', 'replace', UNINSTALL['replace'][0], sudo=True)
    after = run.snapshot('after')
    staged_exit = 0
    if ACTIVE_PROFILE != 'display':
        staged_exit, _ = run.run('uninstall', 'verify-staged-final',
                                 sudo_sh(f'test ! -e {q(STAGED)} && test ! -L {q(STAGED)}'), sudo=True)
    if code != 0 or after['in_aux_kc'] or after['bundle_files'] is not None or staged_exit != 0:
        return finish(run, 'failed', f'replace exit {code}; in AuxKC {after["in_aux_kc"]}; staged check exit {staged_exit}', extra)
    return finish(run, 'removed', f'{BUNDLE_ID} removed and the AuxKC rebuilt without it; reboot to apply', extra)


# ---------------------------------------------------------------------------
# CLI

def select_profile(name):
    global ACTIVE_PROFILE, BUNDLE_ID, BUNDLE, EXECUTABLE, TARGET, STAGED, POLICY, OWNER_APPROVAL
    profile = PROFILES[name]
    ACTIVE_PROFILE = name
    BUNDLE_ID, BUNDLE, EXECUTABLE = profile['bundle_id'], profile['bundle'], profile['executable']
    TARGET = f'{EXT}/{BUNDLE}'
    STAGED = f'/Library/StagedExtensions{TARGET}'
    GUARDS['staged'] = f'ls -ld {q(STAGED)} 2>/dev/null || echo {ABSENT}'
    RECORD['staged'] = GUARDS['staged']
    RECORD['bundle'] = bundle_hash_command(TARGET)
    RECORD['codesign'] = f'[ -d {q(TARGET)} ] && codesign -dvvv {q(TARGET)} 2>&1 || echo {ABSENT}'
    POLICY = (f"sudo -S -p '' sqlite3 -readonly {KEXT_POLICY} " +
              q(f"select 'policy', team_id, bundle_id, allowed, developer_name, flags from kext_policy where "
                f"bundle_id='{BUNDLE_ID}'; select 'history', path, team_id, bundle_id, flags, cdhash from "
                f"kext_load_history_v3 where bundle_id='{BUNDLE_ID}';") + ' 2>&1 || true')
    UNINSTALL['remove'] = (sudo_sh(f'rm -rf {q(TARGET)} {q(TARGET)}.new' +
                           ('; kmutil clear-staging 2>&1 || true' if name == 'display' else f' {q(STAGED)}')), True)
    OWNER_APPROVAL = DISPLAY_OWNER_APPROVAL if name == 'display' else (
        f'Owner: approve {BUNDLE_ID} in Privacy & Security and restart, then run status for this kit.')


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--profile', choices=tuple(PROFILES), default='display')
    parser.add_argument('--host', help='ssh target (default user@host from private/surface-access.json)')
    parser.add_argument('--access', type=Path, default=ACCESS)
    parser.add_argument('--lease-holder', default=None, help='Surface lease holder (default C for display, D for accel and audio)')
    sub = parser.add_subparsers(dest='command', required=True)
    p = sub.add_parser('prepare')
    p.add_argument('--validation', type=Path, help='tools/test-display.py output (report.json, '
                                                                    'candidate/)')
    p.add_argument('--build', type=Path, help='build-display.py output or its build.json (default <validation>/'
                                              'candidate)')
    p.add_argument('--output', type=Path, required=True)
    p.add_argument('--name')
    for name in ('install', 'uninstall', 'status'):
        p = sub.add_parser(name)
        p.add_argument('kit', type=Path, help='a stage-auxkc.py prepare output')
        p.add_argument('--output', type=Path, help='new evidence directory (required unless --dry-run)')
        p.add_argument('--dry-run', action='store_true', help='print the exact command sequence; contact nothing')
        if name == 'install':
            p.add_argument('--no-authorization', action='store_true',
                           help='use kmutil load --no-authorization: rebuilds the AuxKC without owner approval. '
                                'Pass it on every Surface install (AGENTS.md, Surface installs); the default '
                                'kmutil load -p is refused as "not approved to load"')
        if name == 'uninstall':
            p.add_argument('--from-backup', action='store_true',
                           help='restore the AuxKC install saved instead of rebuilding with kmutil create')
    args = parser.parse_args(argv)
    if args.lease_holder is None:
        args.lease_holder = 'C' if args.profile == 'display' else 'D'
    try:
        select_profile(args.profile)
        if args.command == 'prepare':
            if args.profile in ('accel', 'audio'):
                if not args.build: raise AuxError(f'{args.profile} prepare needs --build')
                manifest = (prepare_accel if args.profile == 'accel' else prepare_audio)(args.build, args.output,
                                                                                        args.name)
            else:
                if not args.validation: raise AuxError('display prepare needs --validation')
                manifest = prepare(args.validation, args.output, args.build, args.name)
            print(json.dumps({'kit': str(Path(args.output).resolve()), 'name': manifest['name'],
                              'binary_sha256': manifest['binary_sha256'],
                              'install': f'python3 -I {TOOL} --profile {args.profile} --lease-holder {q(args.lease_holder)} install {q(str(args.output))} --output <evidence dir>'},
                             indent=2))
            return 0
        kit, manifest = verify_kit(args.kit)
        from_backup = getattr(args, 'from_backup', False)
        if args.dry_run:
            no_authorization = getattr(args, 'no_authorization', False)
            steps = plan(args.command, manifest['name'], from_backup=from_backup,
                         no_authorization=no_authorization)
            print(json.dumps({'action': args.command, 'kit': str(kit), 'dry_run': True,
                              'no_authorization': no_authorization if args.command == 'install' else False,
                              'steps': [{'phase': ph, 'label': lb, 'sudo': su, 'command': cmd}
                                        for ph, lb, cmd, su in steps]}, indent=2))
            return 0
        if args.output is None:
            raise AuxError('--output is required (a new evidence directory)')
        transport = lib('stage-xe.py')['make_transport'](args.host, args.access)
        return operate(args.command, kit, args.output, transport, args.lease_holder, from_backup,
                       no_authorization=getattr(args, 'no_authorization', False))
    except AuxError as error:
        print(f'stage-auxkc: {error}', file=sys.stderr)
        return 2


if __name__ == '__main__':
    raise SystemExit(main())
