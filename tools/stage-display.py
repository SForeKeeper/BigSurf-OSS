#!/usr/bin/env python3
"""Freeze a display candidate, and install a prepare-display-kit.py kit on the Surface (#44). Run with python3 -I.

  --validation V --gpu-validation G --output O   freeze a validated, unloaded candidate (archive; no EFI, no Surface)
  install KIT [--reboot] [--force-base]         install a prepare-display-kit.py output (its kit/) through
                                                tools/surface.py; refuses unless the ESP config is the kit's base
                                                (or already the kit)
  uninstall KIT [--reboot]                      install its uninstall-kit/ (the base config, holder C) the same way
  boot-args [--mode M] [--disarm]               print the boot-args diff the owner applies; never writes NVRAM

The kit subcommands mirror tools/stage-xe.py (same ssh transport, read-only ESP hash through the bigsurf-esp
helper, every install through tools/surface.py and its private/deploys/ record). Boot modes (`--mode`, required
unless --disarm):
  ram-early  #36 R2-B early redirect (early bundle org.bigsurf.DisplayEarly, IONDRV keeps the framebuffer on the
             RAM block): bigsurf-ram=3 plus the GGTT window bigsurf-ggtt-start=0x1000000
             bigsurf-ggtt-bytes=0x1000000 (free per Lane D's scan; EarlyRedirect.cpp re-checks it at run time;
             --ggtt-start/--ggtt-bytes override it) and no bigsurf-display
  probe      #36 K5 probe-only class (early bundle org.bigsurf.DisplayEarly): bigsurf-display-probe=1|2
             (--probe-level) plus the same window and no bigsurf-display, so IONDRV stays the framebuffer
  ram-early-xe  #102 RAM scanout and BigSurfXe in one boot: the ram-early tokens plus bigsurfxe=1 and the
             contract token bigsurf-ram-xe=1 (DisplayEarly yields GFX0 after the redirect, BigSurfXe stage 2a
             admits on its facts). Needs --tlbto keep|drop: keep leaves the live tlbto_us=* token as it is, drop
             removes it; the plan never adds tlbto_us=0 (PLAN-102 C-5, decision D-b is the owner's).
  ram-early-fb  #44 H2: the ram-early tokens plus bigsurf-display=2, the adopt token of the Auxiliary-KC
             BigSurfFramebuffer (org.bigsurf.Display, tools/stage-auxkc.py): it adopts DisplayEarly's RAM block
             instead of IONDRV. Without the token the AuxKC kext declines in probe (H1, plain ram-early).
  ram-early-fb-xe  #44 H3: ram-early-xe plus bigsurf-display=2 (same --tlbto rule).
Resolution (#46, `--resolution`, default 1024x768): the GOP mode the kit's OpenCore UEFI.Output.Resolution
selects (tools/prepare-display-kit.py --resolution). DisplayEarly's RAM block is that frame plus a page
(0x301000 at 1024x768, 0x1519000 at 2880x1920) and must fit the GGTT window (EarlyRedirect.cpp
refused-window-small); the default window bytes follow the resolution (0x1000000, 0x2000000 at 2880x1920, start
0x1000000) and a smaller --ggtt-bytes is refused here. The mode is fixed for the boot (no mode switch).
A display boot never carries bigsurfxe=1 (Lane D's arm token; refused) except in ram-early-xe and ram-early-fb-xe,
where it comes only with bigsurf-ram-xe=1; never -v (#36) and none of the display arguments of another mode (bigsurf-display,
bigsurf-ram, bigsurf-gpu-test, bigsurf-ggtt-*, bigsurf-display-probe: DisplayEarly refuses a foreign set,
drivers/Display/EarlyRedirect.cpp). Every other lane's argument is kept (tlbto_us too, outside ram-early-xe).
The retired #44 BAR2 takeover (bigsurf-display=1, modes inherited and ram) is gone with its build variants (ec6e595).
"""
import argparse
from datetime import datetime, timezone
import hashlib
import json
from pathlib import Path
import shlex
import shutil
import subprocess
import sys
import zipfile

ROOT = Path(__file__).resolve().parents[1]
ACCESS = ROOT / 'private/surface-access.json'
KIT_TOOL = 'tools/prepare-display-kit.py'
HOLDER = 'C'
XE_ARM = 'bigsurfxe=1'
# Removed when arming: Lane D's switch (any value; a display boot never carries bigsurfxe=1) and every display
# argument (re-added only as the chosen mode requires; EarlyRedirect.cpp refuses a foreign one).
CONFLICTING_PREFIXES = ('bigsurfxe', 'bigsurf-ram', 'bigsurf-gpu-test', 'bigsurf-ggtt-', 'bigsurf-display-probe',
                        'bigsurf-modes')
DISPLAY_NAMES = ('bigsurf-display', 'bigsurf-display-probe')   # exact names (bigsurf-display=0 is also ours)
# Removed by --disarm: only display arguments (-v and other lanes' arguments stay as the owner left them).
DISARM_PREFIXES = ('bigsurf-ram', 'bigsurf-gpu-test', 'bigsurf-ggtt-', 'bigsurf-display-probe', 'bigsurf-modes')
MODES = ('ram-early', 'probe', 'ram-early-fb')      # display-only boots: never bigsurfxe=1
XE_MODES = ('ram-early-xe', 'ram-early-fb-xe')       # #102: with BigSurfXe under the contract
ALL_MODES = MODES + XE_MODES
PROBE_LEVELS = (1, 2)
RAM_ARM = 'bigsurf-ram=3'                      # EarlyRedirect.cpp earlyRedirectRefusal: ram == 3
XE_CONTRACT = 'bigsurf-ram-xe=1'               # #102 EarlyService.cpp readArgs xeContract (exactly 1)
FB_ARM = 'bigsurf-display=2'                   # #44 BigSurfFramebuffer.cpp probe (and EarlyRedirect.cpp allows it)
TLBTO = 'tlbto_us'                             # #36 diagnostic TLB-timeout override (Lane D's D1 rule)
TLBTO_CHOICES = ('keep', 'drop')               # ram-early-xe only, always explicit
PROBE_ARG = 'bigsurf-display-probe'            # K5 drivers/Display/ProbeOnly.cpp (coordinated by name)
GGTT_START, GGTT_BYTES = 0x1000000, 0x1000000  # PLAN #36 D "Window choice": free per Lane D's GGTT scan
GGTT_LIMITS = (0x800000, 0xfee00000)           # drivers/GPU/GpuMemory.hpp lnlGgttStart / lnlGgttEnd
GGTT_MAX_BYTES = 256 * 1024 * 1024             # EarlyRedirect.cpp window limit
# #46: GOP mode -> default window bytes (coordinator: 0x2000000 at 2880x1920, start unchanged). Both are GOP modes
# of the Surface's panel; the GOP frame is linear, stride width*4.
RESOLUTION_WINDOWS = {'1024x768': 0x1000000, '2880x1920': 0x2000000}
RESOLUTIONS = tuple(RESOLUTION_WINDOWS)
EARLY_TAIL = 4096                              # EarlyRedirect.hpp earlyTailBytes
PAGE = 4096
SUBCOMMANDS = ('install', 'uninstall', 'boot-args')


class StageError(RuntimeError):
    """A refused argument, a failed remote command or a kit that does not verify."""


# ---------------------------------------------------------------------------
# Boot-args (printed, never written)

def resolution_size(resolution):
    """(width, height) of a supported GOP mode name."""
    if resolution not in RESOLUTION_WINDOWS:
        raise StageError(f'resolution {resolution!r}: one of {", ".join(RESOLUTIONS)}')
    width, height = resolution.split('x')
    return int(width), int(height)


def scanout_bytes(width, height):
    """DisplayEarly's RAM block for a linear XRGB8888 GOP frame (EarlyRedirect.cpp earlyScanoutBytes)."""
    return -(-(width * 4 * height + EARLY_TAIL) // PAGE) * PAGE


def ggtt_window(start=GGTT_START, size=None, resolution='1024x768'):
    """The two window tokens, after the checks earlyRedirectRefusal makes (page aligned, nonzero, <= 256 MiB,
    inside the Lunar Lake GGTT) and earlyWindowRefusal's (the RAM block of `resolution` fits). `size` None: the
    resolution's default (RESOLUTION_WINDOWS)."""
    need = scanout_bytes(*resolution_size(resolution))
    size = RESOLUTION_WINDOWS[resolution] if size is None else size
    try:
        start, size = int(str(start), 0), int(str(size), 0)
    except ValueError:
        raise StageError(f'GGTT window {start!r}/{size!r}: integers (0x... allowed)') from None
    if (start % PAGE or size % PAGE or not 0 < size <= GGTT_MAX_BYTES or start < GGTT_LIMITS[0] or
            start + size > GGTT_LIMITS[1]):
        raise StageError(f'GGTT window {start:#x}+{size:#x}: page aligned, nonzero, at most {GGTT_MAX_BYTES:#x} '
                         f'bytes, inside [{GGTT_LIMITS[0]:#x}, {GGTT_LIMITS[1]:#x})')
    if size < need:
        raise StageError(f'GGTT window {size:#x} bytes cannot hold the {resolution} RAM block ({need:#x} = frame + '
                         'one page); DisplayEarly would refuse it as refused-window-small')
    return [f'bigsurf-ggtt-start={start:#x}', f'bigsurf-ggtt-bytes={size:#x}']


def mode_tokens(mode='ram-early', probe_level=1, window=None):
    """The tokens a boot of `mode` must carry, in the order they are appended."""
    if mode not in ALL_MODES:
        raise StageError(f'mode {mode!r}: one of {", ".join(ALL_MODES)}')
    window = window if window is not None else ggtt_window()
    if mode == 'ram-early':
        return [RAM_ARM] + list(window)   # EarlyRedirect.cpp: refuses bigsurf-display other than 0 or 2
    if mode == 'ram-early-xe':
        return [RAM_ARM] + list(window) + [XE_ARM, XE_CONTRACT]   # #102: EarlyRedirect.cpp lifts the xe refusals
    if mode == 'ram-early-fb':
        return [RAM_ARM] + list(window) + [FB_ARM]   # #44 H2: the AuxKC framebuffer adopts the redirect
    if mode == 'ram-early-fb-xe':
        return [RAM_ARM] + list(window) + [XE_ARM, XE_CONTRACT, FB_ARM]   # #44 H3
    if probe_level not in PROBE_LEVELS:
        raise StageError(f'probe level {probe_level!r}: 1 (read-only) or 2 (adds the Stage-2 bind exercise)')
    return [f'{PROBE_ARG}={probe_level}'] + list(window)


def _display_token(name, prefixes):
    return name in DISPLAY_NAMES or any(name.startswith(p) for p in prefixes)


def boot_args_plan(current, arm=True, mode='ram-early', probe_level=1, window=None, tlbto=None):
    """The boot-args a display boot of `mode` needs from `current`: the mode's tokens added (mode_tokens);
    bigsurfxe=*, -v and every other display argument removed; everything else kept in order. `arm=False` only
    removes the display arguments (end of session; -v and other lanes' arguments stay). Returns
    current/proposed, tokens added and removed, the mode's required tokens and the exact tools/surface.py
    command.

    ram-early-xe (#102) keeps bigsurfxe=1 and adds it with bigsurf-ram-xe=1, and needs `tlbto` 'keep' (the live
    tlbto_us=* tokens stay as they are) or 'drop' (they are removed); tlbto_us=0 is never added. Every other mode
    refuses `tlbto` and keeps tlbto_us as before."""
    xe_mode = arm and mode in XE_MODES
    if xe_mode and tlbto not in TLBTO_CHOICES:
        raise StageError(f'{mode} needs an explicit --tlbto keep|drop (no silent tlbto_us carry-over)')
    if not xe_mode and tlbto is not None:
        raise StageError('--tlbto belongs to an armed ram-early-xe or ram-early-fb-xe plan')
    required = mode_tokens(mode, probe_level, window) if arm else []
    tokens = (current or '').split()
    kept, removed = [], []
    for token in tokens:
        name = token.split('=', 1)[0]
        if arm:
            drop = token not in required and (token == '-v' or _display_token(name, CONFLICTING_PREFIXES))
            drop = drop or (xe_mode and tlbto == 'drop' and name == TLBTO)
        else:
            drop = _display_token(name, DISARM_PREFIXES)
        if drop or token in kept:
            removed.append(token)
        else:
            kept.append(token)
    added = [t for t in required if t not in kept]
    kept += added
    if XE_ARM in kept and not (xe_mode and XE_CONTRACT in kept):
        # unreachable by construction; the refusal is the contract (bigsurfxe=1 only with the #102 contract)
        raise StageError('refused: the proposed boot-args would carry bigsurfxe=1 without bigsurf-ram-xe=1')
    if arm and '-v' in kept:   # unreachable by construction (#36: no verbose console drawing)
        raise StageError('refused: the proposed boot-args would carry -v')
    if xe_mode and TLBTO + '=0' in added:   # unreachable by construction (never added, C-5)
        raise StageError('refused: ram-early-xe never adds tlbto_us=0')
    proposed = ' '.join(kept)
    plan = {'current': current, 'proposed': proposed, 'added': added, 'removed': removed,
            'mode': mode if arm else None, 'required': required,
            'changed': proposed != ' '.join(tokens),
            'command': 'python3 -I tools/surface.py boot-args ' + shlex.quote(proposed)}
    if xe_mode:
        plan['tlbto'] = {'choice': tlbto, 'kept': [t for t in kept if t.split('=', 1)[0] == TLBTO]}
    return plan


# ---------------------------------------------------------------------------
# Kit install / uninstall (tools/stage-xe.py transport and ESP helpers, display manifest)

_XE = {}


def xe_tool():
    """tools/stage-xe.py as a library (SshTransport, esp_config_sha, read_boot_args, tree_hashes, ...)."""
    if not _XE:
        import runpy
        _XE.update(runpy.run_path(str(ROOT / 'tools/stage-xe.py')))
    return _XE


def verify_kit(kit):
    """Re-hash a prepare-display-kit.py output (manifest.json, kit/, uninstall-kit/) against its manifest."""
    kit = Path(kit)
    manifest_path = kit / 'manifest.json'
    if not manifest_path.is_file():
        raise StageError(f'{kit} has no manifest.json (not a {KIT_TOOL} kit)')
    manifest = json.loads(manifest_path.read_text())
    if manifest.get('tool') != KIT_TOOL or manifest.get('schema') != 1:
        raise StageError(f'{manifest_path} is not a {KIT_TOOL} schema 1 manifest')
    try:
        now = xe_tool()['tree_hashes'](kit, skip=('manifest.json',))
    except xe_tool()['StageError'] as error:
        raise StageError(str(error)) from None
    if now != manifest.get('kit_files'):
        changed = sorted(k for k in set(now) | set(manifest.get('kit_files', {}))
                         if now.get(k) != manifest['kit_files'].get(k))
        raise StageError('kit differs from its manifest: ' + ', '.join(changed[:10]))
    for part in ('kit', 'uninstall-kit'):
        kit_json = json.loads((kit / part / 'kit.json').read_text())
        if kit_json.get('holder') != HOLDER or kit_json.get('risk') != 'attended':
            raise StageError(f'{part}/kit.json must be holder {HOLDER}, risk attended')
    return manifest


def _xe_call(name, *args, **kw):
    try:
        return xe_tool()[name](*args, **kw)
    except xe_tool()['StageError'] as error:
        raise StageError(str(error)) from None


def install(kit, transport, runner=subprocess.run, reboot=False, force_base=False, access_path=ACCESS):
    """Install the kit when the ESP still holds the config it was prepared from (else refuse unless force_base)."""
    kit = Path(kit).resolve()
    manifest = verify_kit(kit)
    _xe_call('_same_host', transport, access_path)
    esp = _xe_call('esp_config_sha', transport)
    if esp == manifest['staged_config_sha256']:
        return {'action': 'install', 'kit': str(kit), 'esp_config_sha256': esp, 'performed': False,
                'reason': 'already installed'}
    if esp != manifest['base_config_sha256'] and not force_base:
        raise StageError(f'the ESP config ({esp[:16]}) is neither the kit base ({manifest["base_config_sha256"][:16]}) '
                         'nor the kit; another lane installed since the kit was prepared. Re-prepare from the '
                         'installed kit (the newest private/deploys/ record), or pass --force-base after checking '
                         'surface.py status')
    command = _xe_call('_surface', ['install', str(kit / 'kit')] + (['--reboot'] if reboot else []), runner)
    return {'action': 'install', 'kit': str(kit), 'esp_config_sha256_before': esp, 'performed': True,
            'command': command}


def uninstall(kit, transport, runner=subprocess.run, reboot=False, access_path=ACCESS):
    """Install the kit's uninstall-kit/ (its base config, holder C) when the ESP holds exactly this kit."""
    kit = Path(kit).resolve()
    manifest = verify_kit(kit)
    _xe_call('_same_host', transport, access_path)
    esp = _xe_call('esp_config_sha', transport)
    if esp != manifest['staged_config_sha256']:
        raise StageError(f'the ESP config ({esp[:16]}) is not this kit ({manifest["staged_config_sha256"][:16]}); '
                         'nothing of ours to uninstall')
    command = _xe_call('_surface', ['install', str(kit / 'uninstall-kit')] + (['--reboot'] if reboot else []),
                       runner)
    return {'action': 'uninstall', 'kit': str(kit), 'esp_config_sha256_before': esp, 'performed': True,
            'command': command}


def boot_args(transport, disarm=False, mode='ram-early', probe_level=1, window=None, tlbto=None):
    """The plan from the live NVRAM value (the running boot-args when NVRAM is unset); printed, never applied."""
    live = _xe_call('read_boot_args', transport)
    plan = boot_args_plan(live['nvram'] if live['nvram'] is not None else live['running'], arm=not disarm,
                          mode=mode, probe_level=probe_level, window=window, tlbto=tlbto)
    return dict(plan, running=live['running'],
                note='Not applied. The owner applies the command (boot-args are shared with other lanes).')


def kit_main(argv):
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--host', help='ssh target (default user@host from private/surface-access.json)')
    parser.add_argument('--access', type=Path, default=ACCESS)
    sub = parser.add_subparsers(dest='command', required=True)
    for name in ('install', 'uninstall'):
        p = sub.add_parser(name)
        p.add_argument('kit', type=Path, help='prepare-display-kit.py output directory')
        p.add_argument('--reboot', action='store_true')
        if name == 'install':
            p.add_argument('--force-base', action='store_true')
    p = sub.add_parser('boot-args')
    p.add_argument('--disarm', action='store_true',
                   help='only remove the display arguments (bigsurf-display*, bigsurf-ram, bigsurf-ggtt-*, '
                        'bigsurf-gpu-test; end of session)')
    p.add_argument('--mode', choices=ALL_MODES,
                   help='required unless --disarm: ram-early (#36 R2-B early redirect, IONDRV on RAM), probe (K5 '
                        'probe-only), ram-early-xe (#102: ram-early plus bigsurfxe=1 bigsurf-ram-xe=1, needs '
                        '--tlbto), ram-early-fb (#44 H2: ram-early plus bigsurf-display=2) or ram-early-fb-xe (#44 '
                        'H3: ram-early-xe plus bigsurf-display=2, needs --tlbto); all take the window')
    p.add_argument('--tlbto', choices=TLBTO_CHOICES,
                   help='ram-early-xe and ram-early-fb-xe only, required there: keep the live tlbto_us=* token as it is, or drop it '
                        '(tlbto_us=0 is never added)')
    p.add_argument('--probe-level', type=int, choices=PROBE_LEVELS, default=1,
                   help='probe mode: 1 read-only, 2 adds the Stage-2 bind/verify/unbind exercise')
    p.add_argument('--resolution', choices=RESOLUTIONS, default='1024x768',
                   help='#46: the kit\'s GOP mode (UEFI.Output.Resolution); sets the default window bytes and the '
                        'minimum (frame + one page)')
    p.add_argument('--ggtt-start', default=hex(GGTT_START), help='GGTT window start (PLAN #36 D)')
    p.add_argument('--ggtt-bytes', help='GGTT window size (default: by --resolution, 0x1000000 or 0x2000000)')
    args = parser.parse_args(argv)
    try:
        if args.command == 'boot-args':
            if (args.mode is None) != args.disarm:
                raise StageError('boot-args needs --mode (' + ', '.join(ALL_MODES) + ') or --disarm, not both')
            window = ggtt_window(args.ggtt_start, args.ggtt_bytes, args.resolution)   # refuse before any ssh
            boot_args_plan('', arm=not args.disarm, mode=args.mode, probe_level=args.probe_level, window=window,
                           tlbto=args.tlbto)   # refuse a missing/foreign --tlbto before any ssh
        transport = _xe_call('make_transport', args.host, args.access)
        if args.command == 'install':
            out = install(args.kit, transport, reboot=args.reboot, force_base=args.force_base,
                          access_path=args.access)
        elif args.command == 'uninstall':
            out = uninstall(args.kit, transport, reboot=args.reboot, access_path=args.access)
        else:
            out = boot_args(transport, disarm=args.disarm, mode=args.mode, probe_level=args.probe_level,
                            window=window, tlbto=args.tlbto)
    except StageError as error:
        print(f'stage-display: {error}', file=sys.stderr)
        return 2
    print(json.dumps(out, indent=2))
    return 0


# ---------------------------------------------------------------------------
# Freeze (the original tool)


def digest(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def require(condition, message):
    if not condition:
        raise ValueError(message)


def freeze(argv=None):
    parser = argparse.ArgumentParser(description='Freeze a validated, unloaded display candidate; never prepare '
                                                 'or deploy EFI.')
    parser.add_argument('--validation', type=Path, required=True)
    parser.add_argument('--gpu-validation', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args(argv)
    output = args.output.resolve()
    archive = output.with_name(output.name + '.zip')
    require(not output.exists() and not archive.exists(), 'output/archive must not exist')
    validation = json.loads((args.validation / 'report.json').read_text())
    gpu = json.loads((args.gpu_validation / 'report.json').read_text())
    require(validation['offline_verdict'] == 'PASS' and validation['counts']['FAIL'] == 0,
            'display validation did not pass')
    require(gpu['passed'] and gpu['verdicts']['FAIL'] == 0, 'GPU validation did not pass')
    require(validation['source_hashes'] == validation['source_hashes_after'], 'source changed during validation')
    for record in (validation, gpu):
        for relative, expected in record['source_hashes'].items():
            path = (ROOT / relative).resolve()
            require(path.is_relative_to(ROOT) and digest(path) == expected, 'source changed: ' + relative)
    for relative, expected in validation['evidence_hashes'].items():
        path = (args.validation / relative).resolve()
        require(path.is_relative_to(args.validation.resolve()) and digest(path) == expected,
                'validation evidence changed: ' + relative)
    candidate = args.validation / 'candidate'
    build_file = candidate / 'build.json'
    require(digest(build_file) == validation['candidate_build_json_sha256'], 'build record changed')
    build = json.loads(build_file.read_text())
    binary = candidate / 'BigSurfDisplay.kext/Contents/MacOS/BigSurfDisplay'
    binary_hash = digest(binary)
    require(binary_hash == build['binary_sha256'] == validation['candidate_binary_sha256'], 'binary changed')
    require(build['variant'] == 'adopt', 'unknown build variant (the framebuffer builds only `adopt`, ec6e595)')
    output.mkdir(parents=True)
    shutil.copytree(candidate / 'BigSurfDisplay.kext', output / 'BigSurfDisplay.kext')
    shutil.copy2(build_file, output / 'build.json')
    shutil.copy2(args.validation / 'report.json', output / 'offline-validation.json')
    shutil.copy2(args.gpu_validation / 'report.json', output / 'gpu-host-validation.json')
    source_hashes = dict(validation['source_hashes'], **gpu['source_hashes'])
    source_hashes[str(Path(__file__).resolve().relative_to(ROOT))] = digest(Path(__file__))
    for relative in source_hashes:
        target = output / 'source' / relative
        target.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(ROOT / relative, target)
        require(digest(target) == source_hashes[relative], 'source changed while freezing: ' + relative)
    instructions = (
        'Unloaded offline candidate for macOS 26.7.1 / 25G241 x86_64.\n'
        'Variant: ' + build['variant'] + '\n'
        'This package is not an EFI deployment and has not been tested on the Surface.\n'
        'org.bigsurf.Display links IOGraphicsFamily, so it loads only from the Auxiliary KC\n'
        '(tools/stage-auxkc.py); OpenCore cannot inject it.\n'
        'It adopts BigSurfDisplayEarly\'s RAM scanout and requires bigsurf-display=2 and\n'
        'bigsurf-ram=3 plus the GGTT window; without a redirect it declines and IONDRV keeps GFX0.\n'
        'Hardware acceptance requires the owner present.\n'
    )
    (output / 'STAGE.txt').write_text(instructions)
    manifest = {
        'schema': 1, 'artifact': output.name, 'created_utc': datetime.now(timezone.utc).isoformat(),
        'target': 'macOS 26.7.1 25G241 x86_64', 'variant': build['variant'],
        'binary_sha256': binary_hash, 'hardware_qualified': False, 'surface_accessed': False,
        'efi_deployment_prepared': False, 'source_hashes': source_hashes,
        'files': {str(p.relative_to(output)): digest(p) for p in sorted(output.rglob('*')) if p.is_file()},
    }
    (output / 'manifest.json').write_text(json.dumps(manifest, indent=2) + '\n')
    with zipfile.ZipFile(archive, 'x', compression=zipfile.ZIP_DEFLATED) as bundle:
        for path in sorted(output.rglob('*')):
            if path.is_file():
                bundle.write(path, path.relative_to(output.parent))
    with zipfile.ZipFile(archive) as bundle:
        require(bundle.testzip() is None, 'archive verification failed')
        for relative, expected in manifest['files'].items():
            require(hashlib.sha256(bundle.read(output.name + '/' + relative)).hexdigest() == expected,
                    'archive member differs: ' + relative)
    print(json.dumps({'artifact': str(archive), 'sha256': digest(archive), 'binary_sha256': binary_hash}))


def main(argv=None):
    argv = sys.argv[1:] if argv is None else list(argv)
    if any(a in SUBCOMMANDS for a in argv):
        return kit_main(argv)
    freeze(argv)
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
