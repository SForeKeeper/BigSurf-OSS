#!/usr/bin/env python3
"""#44/#36 acceptance evidence for BigSurfDisplay over ssh (read-only). Run with python3 -I.

Model: tools/test-gpu-xe.py remote. One run = one evidence directory (commands.jsonl, raw/, prechecks.json,
report.json, summary.json, summary.txt) for one boot. Nothing is written on the Surface: no sudo, no sysctl
write, no boot-args, no ESP access; the owner reboots through tools/surface.py.

--mode (tools/stage-display.py boot-args --mode, required): ram-early (#36 R2-B early redirect: BigSurfDisplayEarly
moves the scanout and the console to RAM before IONDRV starts; IONDRV stays the framebuffer, on the RAM block),
probe (#36 K5 probe-only class; IONDRV stays the framebuffer) or ram-early-xe (#102: ram-early plus bigsurfxe=1
bigsurf-ram-xe=1; DisplayEarly yields GFX0 to BigSurfXe after the redirect), ram-early-fb (#44 H2: ram-early plus
bigsurf-display=2; the Auxiliary-KC BigSurfFramebuffer adopts DisplayEarly's RAM block instead of IONDRV) or
ram-early-fb-xe (#44 H3: ram-early-xe plus bigsurf-display=2). The retired #44 BAR2 takeover modes (inherited, ram:
bigsurf-display=1) are gone with their build variants (ec6e595).
--aux-inert (ram-early only, #44 H1: org.bigsurf.Display installed by tools/stage-auxkc.py, no adopt token) adds the
AUX rows. They read `kmutil showloaded --collection aux`, so the kmutil guards of tools/stage-auxkc.py apply as
three more prechecks that cannot be forced: RUN-NO-MEASUREMENT (no trace is running), RUN-NO-XE-STAGE (BigSurfXe is
not in the middle of an operation on the GPU) and RUN-NO-CONFIG-READER (no other kext tool runs); in --collect kmutil
runs only when they hold at capture time.

Prechecks (refused with exit 3 unless --force-precheck, which never overrides RUN-LEASE or RUN-BOOTARGS-NO-XE):
lease holder C, kern.bootargs with the mode's arguments (ram-early: bigsurf-ram=3 and bigsurf-ggtt-start/-bytes;
probe: bigsurf-display-probe=1|2 and the window), without bigsurfxe=1, -v or another mode's display arguments
(bigsurf-display, bigsurf-ram, bigsurf-gpu-test, bigsurf-ggtt-*, bigsurf-display-probe), uptime >= 180 s, pmset
sleep/displaysleep 0, display-sleep assertion held, WindowServer not runaway.
RUN-BOOTARGS-NO-XE allows bigsurfxe=1 only in ram-early-xe and only together with bigsurf-ram-xe=1 (both are
required there); RUN-BOOTARGS-TLBTO-NOTE records the tlbto_us tokens of a ram-early-xe boot (either way passes).
--collect skips them (after a black screen, a hang or a power-cycle).

Evidence, then verdicts from the drivers' contracts (drivers/Display/EarlyService.cpp, ProbeOnly.cpp, README.md):
ram-early mode (drivers/Display/EarlyService.cpp):
  EARLY-SERVICE          exactly one BigSurfDisplayEarly
  EARLY-REDIRECT         BigSurfRamScanout redirected, BigSurfRamScanoutResult 0, failed step none
  RAM-INHERITED-PTE      BigSurfRamScanoutInheritedPte 0 (K1: the old plane's PTEs map the GOP's stolen pages)
  RAM-GGTT-WRITES        GGTT PTE writes >= pages of BigSurfRamScanoutBytes and media barriers >= writes // 63
                         (Wa_22019338487)
  RAM-UNDERRUN           the pipe FIFO-underrun property says none (K4, G6)
  RAM-PAT-WRITES         PAT writes 0..2 (K3: index 3 programmed only where it read 0, one per GT)
  EARLY-NDRV-RANGE       the IOBootNDRV rule picked our appended range (BigSurfRamScanoutNdrvRange equals
                         BigSurfRamScanoutDeviceMemoryIndex)
  EARLY-IONDRV-OWNER     one IONDRVFramebuffer, the only IOFramebuffer, no BigSurfFramebuffer
  RAM-LOG-REDIRECT       an "early redirect state=redirected" kernel line this boot
  EARLY-FINDINGS         info: every BigSurfRam* property (physical base, GGTT address, DMA, steps)
  with an expected mode (--expect-mode or the kit's resolution; #46, every ram-early mode):
  EARLY-MAP-BYTES        BigSurfRamScanoutBytes = the mode's RAM block, width*4*height + one page, page-rounded
                         (0x301000 at 1024x768, 0x1519000 at 2880x1920)
  EARLY-PLANE-SIZE       BigSurfRamScanoutInherited plane-size = (height-1)<<16 | (width-1) and stride*64 = width*4
                         (not-run when the early binary predates the field)
  EARLY-PIPESRC          its pipesrc = (width-1)<<16 | (height-1); the scaler word (off, 1:1 or upscaled to the
                         window) is in the reason
  LIVENESS-EARLY         BigSurfDisplayEarly and IONDRVFramebuffer still present
ram-early --aux-inert (#44 H1), in addition:
  AUX-IN-COLLECTION      org.bigsurf.Display listed by kmutil showloaded --collection aux (loaded or unloaded;
                         which one is in the reason)
  AUX-INERT              no BigSurfFramebuffer and no BigSurfFramebufferAdopt on GFX0 (its probe declined without
                         bigsurf-display=2, start never ran); IONDRV unchanged is EARLY-IONDRV-OWNER
ram-early-fb (#44 H2; drivers/Display/BigSurfFramebuffer.cpp start, EarlyAdoption.cpp): the ram-early rows with
EARLY-IONDRV-OWNER replaced (LIVENESS-EARLY wants no IONDRVFramebuffer), plus
  FB-ADOPT               GFX0 BigSurfFramebufferAdopt adopted (refused-<reason> names the refusal)
  FB-SOLE                one BigSurfFramebuffer, the only IOFramebuffer, no IONDRVFramebuffer; GFX0 (8086:64a0 sub
                         1414:0093) has it as a child and no IONDRVFramebuffer
  FB-SERVICE             BigSurfDisplayCapability adopted-early-ram, IOFBMemorySize = aperture bytes; IOFB0Hz is
                         absent with valid DisplayEarly panel timing and true only when that timing is unavailable
  FB-APERTURE            BigSurfFramebufferAperture/-ApertureBytes = DisplayEarly's BigSurfRamScanoutPhysical/-Bytes,
                         BigSurfFramebufferRangeIndex = BigSurfRamScanoutDeviceMemoryIndex = 3, and the aperture lies
                         outside BAR0 and BAR2 (GFX0 assigned-addresses; not-run without them)
  FB-MODE                IOFBConfig IOFBModes: the one inherited mode ID 1, depth 0, flags Valid|Safe
  FB-CONSOLE             that mode is the firmware mode (--expect-mode or the kit's resolution; not-run without)
                         and the aperture holds it (32-bit pixels)
  FB-WINDOWSERVER        an IOFramebufferUserClient created by WindowServer under BigSurfFramebuffer
  FB-PROFILER            system_profiler's resolution equals the mode when it reports one (info if none)
  FB-NATIVE              the inherited mode's Native|ValidForHiRes flags are set exactly when its dimensions equal
                         DisplayEarly's valid BigSurfPanelTiming active area; unknown timing carries neither flag
  LIVENESS-FRAMEBUFFER   BigSurfFramebuffer still there at the end
ram-early-fb-xe (#44 H3): the ram-early-fb rows plus the ram-early-xe rows.
ram-early-xe mode: the ram-early rows, plus (drivers/Display/EarlyService.cpp publishContract, PLAN-102 C-3/C-4)
  EARLY-XE-CONTRACT      BigSurfRamScanoutProviderOpen yielded, BigSurfRamScanoutContract 1,
                         BigSurfRamScanoutPowerIdle true, BigSurfRamScanoutPatIndex published
  EARLY-XE-WINDOW        BigSurfRamScanoutWindowBase/-Bytes equal the boot-arg window, and the RAM block
                         [BigSurfRamScanoutGpu, +Bytes) lies inside it
  EARLY-XE-SERVICE       one BigSurfXe service, BigSurfXeState armed-idle (no stage run yet in this boot)
  RAM-LOG-XE-CONTRACT    an "early xe contract open=yielded" kernel line this boot
probe mode:
  PROBE-SERVICE          exactly one probe class service, its level equal to bigsurf-display-probe
  PROBE-BASELINE-OWNER   IONDRVFramebuffer the only IOFramebuffer, no BigSurfFramebuffer
  PROBE-RESULT           probe state completed, result 0
  PROBE-EXERCISE         level 2 only: the Stage-2 exercise completed, result 0
  PROBE-FINDINGS         info: every BigSurf* property the probe published (plane, PTE, PAT, DMA, would request)
  LIVENESS-PROBE         the probe service and IONDRVFramebuffer still present
Property names published by K3-K5 are in PENDING_PROPERTIES and PROBE_*; a row whose property is absent
(an older binary) is not-run (blocks `passed`), never a pass.
Rows with status `info` are evidence only and do not decide `passed`; `not-run` blocks it. Pixels (colour,
pitch, bounds, cursor) need the owner's eyes.
"""
import argparse
import hashlib
import json
from pathlib import Path
import re
import runpy
import struct
import sys
import time

ROOT = Path(__file__).resolve().parents[1]
CLASS = 'BigSurfIntelFramebuffer'
LEASE_PATH = '/Users/Shared/bigsurf-lease.json'  # tools/surface.py LEASE
UPTIME_MIN_S = 180
# Allow ordinary software compositing. The precheck uses the higher of the
# mean CPU sample and the rate calculated from WindowServer's CPU time.
WINDOWSERVER_CPU_LIMIT = 90.0


class FormatError(ValueError):
    """Remote output that does not have the expected shape."""


_probes = runpy.run_path(str(ROOT / 'tools/display-probes-xe.py'), init_globals={'FormatError': FormatError})
CPU_SAMPLES = _probes['CPU_SAMPLES']
parse_ioreg_entries = _probes['parse_ioreg_entries']
parse_ps_time = _probes['parse_ps_time']
parse_windowserver_cpu = _probes['parse_windowserver_cpu']

XE_ARM = 'bigsurfxe=1'
CONFLICTING_PREFIXES = ('bigsurf-ram', 'bigsurf-gpu-test', 'bigsurf-ggtt-', 'bigsurf-display-probe')
MODES = ('ram-early', 'probe', 'ram-early-fb')      # display-only boots: never bigsurfxe=1
XE_MODES = ('ram-early-xe', 'ram-early-fb-xe')       # #102: with BigSurfXe under the contract
FB_MODES = ('ram-early-fb', 'ram-early-fb-xe')       # #44: the AuxKC BigSurfFramebuffer adopts the redirect
ALL_MODES = MODES + XE_MODES
XE_CONTRACT = 'bigsurf-ram-xe=1'                     # EarlyService.cpp readArgs xeContract
FB_ARM = 'bigsurf-display=2'                         # BigSurfFramebuffer.cpp probe (tools/stage-display.py FB_ARM)
FB_CAPABILITY = 'adopted-early-ram'                  # BigSurfFramebuffer.cpp start
FB_ADOPT = 'BigSurfFramebufferAdopt'                 # on GFX0: adopted | refused-<reason>
FB_PROPERTIES = {'aperture': 'BigSurfFramebufferAperture', 'bytes': 'BigSurfFramebufferApertureBytes',
                 'range': 'BigSurfFramebufferRangeIndex'}
FB_RANGE_INDEX = 3                                   # GFX0 ranges BAR0, BAR2, 2 MiB, then DisplayEarly's (H4)
PCI = {'vendor-id': 0x8086, 'device-id': 0x64a0, 'subsystem-vendor-id': 0x1414, 'subsystem-id': 0x0093}
BAR_REGISTERS = {0x10: 'BAR0', 0x18: 'BAR2'}         # assigned-addresses phys.hi low byte
TLBTO = 'tlbto_us'
RAM_ARM = 'bigsurf-ram=3'
PROBE_ARG = 'bigsurf-display-probe'
WINDOW_ARGS = ('bigsurf-ggtt-start', 'bigsurf-ggtt-bytes')
# Published by drivers/Display/EarlyService.cpp on BigSurfDisplayEarly.
RAM_STATE, RAM_RESULT = 'BigSurfRamScanout', 'BigSurfRamScanoutResult'
RAM_INHERITED_PTE = 'BigSurfRamScanoutInheritedPte'   # K1 (G1): BigSurfGpu::Result of the stolen-PTE check, 0 = Ok
# PAT-write count, underrun flags, GGTT write/barrier counters (EarlyService.cpp). Absent: the rows are not-run.
PENDING_PROPERTIES = {
    'writes': 'BigSurfRamScanoutWrites',          # GGTT PTE writes (GpuMemory writeCount)
    'barriers': 'BigSurfRamScanoutBarriers',      # Wa_22019338487 media barriers (GpuMemory barrierCount)
    'underrun': 'BigSurfRamScanoutUnderrun',      # pipe FIFO-underrun status before/after the flip (0 = none)
    'pat_writes': 'BigSurfRamScanoutPatWrites',   # PAT index 3 programming writes (0..2)
}
BARRIER_EVERY = 63                                # GpuMemory.cpp Wa_22019338487 cadence
PAGE = 4096
# K5 probe-only class (drivers/Display/ProbeOnly.cpp, own IOMatchCategory), in the early bundle
# org.bigsurf.DisplayEarly (#36 R2-A; OpenCore-injectable, IOService only).
PROBE_CLASS = 'BigSurfDisplayProbe'
PROBE_PROPERTIES = {
    'level': 'BigSurfProbeLevel',                 # 1 or 2, the boot-arg it ran
    'state': 'BigSurfProbe',                      # 'completed' or a refusal string
    'result': 'BigSurfProbeResult',               # Status code, 0 = Ok
    'exercise': 'BigSurfProbeExercise',           # level 2: 'completed' or 'failed-retained'
    'exercise_result': 'BigSurfProbeExerciseResult',
}
PROBE_DONE = 'completed'
# #36 R2-B early redirect class (drivers/Display/EarlyService.cpp) in org.bigsurf.DisplayEarly.
EARLY_CLASS = 'BigSurfDisplayEarly'
EARLY_DONE = 'redirected'
EARLY_PROPERTIES = {
    'failed_step': 'BigSurfRamScanoutFailedStep',     # 'none' on success (EarlyRedirect.cpp redirectStepName)
    'bytes': 'BigSurfRamScanoutBytes',                # RAM block: frame + one page (IONDRV's +128 aperture)
    'ndrv_range': 'BigSurfRamScanoutNdrvRange',       # bootNdrvRange() index after the console move
    'device_index': 'BigSurfRamScanoutDeviceMemoryIndex',
}
# #102 C-3/C-4: EarlyService.cpp publishContract (bigsurf-ram-xe=1 after a redirect only).
XE_CONTRACT_PROPERTIES = {
    'open': 'BigSurfRamScanoutProviderOpen',          # 'yielded' (IOPCIDevice open given back) or 'held'
    'contract': 'BigSurfRamScanoutContract',          # 1
    'idle': 'BigSurfRamScanoutPowerIdle',             # bool: no FORCEWAKE held by DisplayEarly
    'pat_index': 'BigSurfRamScanoutPatIndex',         # PAT index of the RAM PTEs (3 on the Surface)
    'window_base': 'BigSurfRamScanoutWindowBase',     # the boot-arg window DisplayEarly used
    'window_bytes': 'BigSurfRamScanoutWindowBytes',
    'gpu': 'BigSurfRamScanoutGpu',                    # GGTT address of the RAM block
}
XE_CLASS = 'BigSurfXe'
# DisplayEarly evidence for the inherited GOP mode and the timing generator that scans it out.
RAM_INHERITED = 'BigSurfRamScanoutInherited'      # "ddi2=.. ps=.. win-size=.. pipesrc=.. plane-size=.. stride=.."
PANEL_TIMING = 'BigSurfPanelTiming'                # PanelFacts.hpp field order
NATIVE_FLAGS = 0x02000000 | 0x00800000            # kDisplayModeNativeFlag | kDisplayModeValidForHiResFlag
EARLY_TAIL = 4096                                 # EarlyRedirect.hpp earlyTailBytes
PROBE_FINDINGS_PREFIX = 'BigSurf'   # every BigSurf* property of the probe service goes into PROBE-FINDINGS
NOT_OVERRIDABLE = ('RUN-LEASE', 'RUN-BOOTARGS-NO-XE', 'RUN-NO-MEASUREMENT', 'RUN-NO-XE-STAGE',
                   'RUN-NO-CONFIG-READER')   # the last three: --aux-inert only (tools/stage-auxkc.py's kmutil guards)
AUX = None   # tools/stage-auxkc.py as a library (guards, kmutil queries), loaded on first use


def aux_tool():
    global AUX
    if AUX is None:
        AUX = runpy.run_path(str(ROOT / 'tools/stage-auxkc.py'))
    return AUX
# IOLog prefixes in drivers/Display and drivers/GPU (EarlyService.cpp, ProbeOnly.cpp, BigSurfFramebuffer.cpp:
# the framebuffer logs only a refusal).
LOG_PREFIXES = ('BigSurfDisplay', 'BigSurfFramebuffer', 'BigSurfGPU')
LOG_PREDICATE = ('process == "kernel" AND (' +
                 ' OR '.join(f'eventMessage CONTAINS "{p}"' for p in LOG_PREFIXES) + ')')
LOG_FAILURE_RE = re.compile(r'qualification failed|retained|refused|failed', re.I)
INHERITED_MODE = 1                      # BigSurfFramebuffer::inheritedMode
# kDisplayModeValidFlag | kDisplayModeSafeFlag. The driver reports Valid|Safe|Default (0x7), but IOFBConfig holds
# the mode list IOGraphics rebuilt: 0xb (Valid|Safe|AlwaysShow) on the Surface for our mode and IONDRV's alike.
MODE_FLAGS = 0x1 | 0x2
RESOLUTION_RE = re.compile(r'([0-9]{3,5})\s*x\s*([0-9]{3,5})')

QUERIES = {
    'lease': f'cat {LEASE_PATH} 2>/dev/null || true',
    'clock': 'sysctl -n kern.boottime; date +%s',
    'pmset': 'pmset -g',
    'display-assertion': "pmset -g assertions | grep -c 'PreventUserIdleDisplaySleep[[:space:]]*1' || true",
    'bigsurf-framebuffer': f'ioreg -a -l -r -c {CLASS} -d 2',   # -l: the user clients' IOUserClientCreator
    'probe-service': f'ioreg -a -r -c {PROBE_CLASS} -d 1',
    'early-service': f'ioreg -a -r -c {EARLY_CLASS} -d 1',
    'xe-service': f'ioreg -a -r -c {XE_CLASS} -d 1',     # ram-early-xe only
    'iondrv': 'ioreg -a -r -c IONDRVFramebuffer -d 1',
    'framebuffers': 'ioreg -a -r -c IOFramebuffer -d 1',
    'gfx0': 'ioreg -a -r -n GFX0 -d 2',
    'ioreg-summary': 'ioreg -l -w0 | grep -i -A3 framebuffer || true',
    'system-profiler': 'system_profiler SPDisplaysDataType -json',
    'windowserver-defaults': ('defaults read /Library/Preferences/com.apple.windowserver.displays 2>/dev/null || '
                              'defaults read /Library/Preferences/com.apple.windowserver 2>/dev/null || echo unset'),
    'windowserver-pid': 'pgrep -x WindowServer || true',
    'windowserver-cpu': _probes['WINDOWSERVER_CPU_COMMAND'],
    'log-show': '/usr/bin/log show --last boot --style ndjson --predicate ' + "'" + LOG_PREDICATE + "'",
    'echo': 'echo bigsurf-display-alive',
    'panics': 'ls -1t /Library/Logs/DiagnosticReports 2>/dev/null | grep -i -E "panic|kernel" | head -20 || true',
    # --aux-inert only (#44 H1); the same commands as tools/stage-auxkc.py GUARDS/RECORD (a test keeps them equal)
    'processes': 'ps -axww -o args= # bigsurf-auxkc-ps',
    'aux-loaded': 'kmutil showloaded --collection aux 2>&1 || true',
    'aux-unloaded': 'kmutil showloaded --collection aux --show unloaded 2>&1 || true',
}

LIMITATIONS = [
    'One run is evidence for one boot; acceptance needs the owner\'s batched visual checks (picture, colour, pitch, '
    'bounds, cursor) recorded with each run.',
    'Registry properties only: row bytes and pixel order are not published; correct colour/pitch/bounds is the '
    'owner\'s visual check.',
    'No GT reset and no native mode programming are not measurable from ssh beyond the absence of kernel lines.',
    'ram-early: redirected and result 0 show the flip, not correct pixels; #36 itself needs '
    'tools/issue36/session.sh fbwrite against the RAM aperture.',
    'probe mode reads what the K5 class published; it never shows that a later takeover would latch.',
    'system_profiler reads the GPU\'s PCI identity; run only on an idle desktop (#36: config reads during heavy '
    'aperture drawing can stall).',
]


def sha256(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


# ---------------------------------------------------------------------------
# Parsers

def entry_class(entry):
    return entry.get('IOObjectClass') or entry.get('IOClass')


def children(entry):
    return [c for c in entry.get('IORegistryEntryChildren') or [] if isinstance(c, dict)]


def parse_pmset(text):
    out = {}
    for key in ('displaysleep', 'sleep'):
        match = re.search(rf'^\s*{key}\s+([0-9]+)', text, re.M)
        out[key] = int(match.group(1)) if match else None
    return out


def parse_uptime(text):
    lines = text.splitlines()
    match = re.search(r'sec = ([0-9]+)', lines[0]) if lines else None
    if not match or len(lines) < 2 or not lines[1].strip().isdigit():
        raise FormatError(f'kern.boottime/date output {text!r}')
    boot, now = int(match.group(1)), int(lines[1].strip())
    return {'boottime': boot, 'now': now, 'uptime_s': now - boot}


def parse_mode_info(data):
    """IOFBConfig IOFBModes `DM` bytes (IODisplayModeInformation) -> dict."""
    data = bytes(data or b'')
    if len(data) < 20:
        raise FormatError(f'DM has {len(data)} bytes, want >= 20')
    width, height, refresh, depth, flags = struct.unpack('<IIIiI', data[:20])
    return {'width': width, 'height': height, 'refresh_1616': refresh, 'max_depth_index': depth, 'flags': flags}


def number(value):
    """A registry number: int, or little-endian bytes (PCI ids are 4-byte data in ioreg -a)."""
    if isinstance(value, bool):
        return None
    if isinstance(value, int):
        return value
    if isinstance(value, (bytes, bytearray)) and 1 <= len(value) <= 8:
        return int.from_bytes(bytes(value), 'little')
    return None


def panel_timing(value):
    """DisplayEarly's validated PanelFacts.hpp timing, None when absent, or () when malformed."""
    if value is None:
        return None
    if not isinstance(value, list) or len(value) != 10:
        return ()
    fields = tuple(number(v) for v in value)
    if None in fields:
        return ()
    clock, hactive, htotal, hsync_start, hsync_end, vactive, vtotal, vsync_start, vsync_end, sync = fields
    valid = (clock > 0 and hactive > 0 and vactive > 0 and htotal <= 0xffff and vtotal <= 0xffff and
             hactive < hsync_start <= hsync_end <= htotal and vactive < vsync_start <= vsync_end <= vtotal and
             sync <= 3)
    return fields if valid else ()


def parse_framebuffer(entry):
    """The contract view of one BigSurfFramebuffer registry entry."""
    config = entry.get('IOFBConfig') if isinstance(entry.get('IOFBConfig'), dict) else {}
    modes = []
    for mode in config.get('IOFBModes') or []:
        if not isinstance(mode, dict):
            continue
        record = {'id': mode.get('ID')}
        try:
            record.update(parse_mode_info(mode.get('DM')))
        except FormatError as error:
            record['error'] = str(error)
        modes.append(record)
    clients = [{'class': entry_class(c), 'creator': c.get('IOUserClientCreator')} for c in children(entry)
               if 'UserClient' in (entry_class(c) or '')]
    return {'capability': entry.get('BigSurfDisplayCapability'),
            'memory_size': number(entry.get('IOFBMemorySize')), 'zero_hz': entry.get('IOFB0Hz'),
            'config_zero_hz': config.get('IOFB0Hz'), 'modes': modes, 'user_clients': clients,
            'children': [entry_class(c) for c in children(entry)]}


def parse_profiler(text):
    """system_profiler SPDisplaysDataType -json -> {'gpus': [...], 'displays': [{'name', 'resolution', ...}]}."""
    try:
        data = json.loads(text) if text.strip() else {}
    except ValueError as error:
        raise FormatError(f'system_profiler json: {error}') from None
    gpus, displays = [], []
    for gpu in data.get('SPDisplaysDataType') or []:
        gpus.append({k: gpu.get(k) for k in ('_name', 'spdisplays_device-id', 'spdisplays_vendor',
                                             'spdisplays_vram', 'sppci_kextinfo')})
        for display in gpu.get('spdisplays_ndrvs') or []:
            text_value = display.get('_spdisplays_pixels') or display.get('_spdisplays_resolution') or ''
            match = RESOLUTION_RE.search(str(text_value))
            displays.append({'name': display.get('_name'), 'resolution': text_value,
                             'width': int(match.group(1)) if match else None,
                             'height': int(match.group(2)) if match else None})
    return {'gpus': gpus, 'displays': displays}


def parse_log_ndjson(text):
    """`log show --style ndjson` -> our kernel lines and the failure lines among them."""
    lines, failures, errors = [], [], []
    for number_, raw in enumerate(text.splitlines(), 1):
        raw = raw.strip()
        if not raw or not raw.startswith('{'):
            continue
        try:
            record = json.loads(raw)
        except ValueError:
            errors.append(f'line {number_}: not json')
            continue
        message = record.get('eventMessage') or ''
        if not any(p in message for p in LOG_PREFIXES):
            continue
        lines.append({'timestamp': record.get('timestamp'), 'message': message})
        if LOG_FAILURE_RE.search(message):
            failures.append(message)
    return {'lines': lines, 'failures': failures, 'errors': errors}


def parse_mode_text(value):
    match = re.fullmatch(r'([0-9]{3,5})x([0-9]{3,5})', value or '')
    return (int(match.group(1)), int(match.group(2))) if match else None


# ---------------------------------------------------------------------------
# Remote run

class LoggedTransport:
    """Wraps the stage-xe transport and records every command into commands.jsonl."""

    def __init__(self, inner, path):
        self.inner, self.path = inner, path
        self.host = getattr(inner, 'host', None)

    def run(self, command, data=None, timeout=300, secret=False):
        if data is not None or secret:
            raise RuntimeError('test-display-remote is read-only: no stdin, no sudo')
        started = time.monotonic()
        result = self.inner.run(command, timeout=timeout)
        with open(self.path, 'a') as stream:
            stream.write(json.dumps({'command': command, 'stdin': None, 'exit': result.returncode,
                                     'seconds': round(time.monotonic() - started, 3),
                                     'stdout_bytes': len(result.stdout or b'')}) + '\n')
        return result


class Remote:
    def __init__(self, output, args, transport, tool):
        self.output, self.args, self.tool = output, args, tool
        self.t = LoggedTransport(transport, output / 'commands.jsonl')
        self.raw = output / 'raw'
        self.raw.mkdir()
        self.count = 0
        self.steps = []
        self.ws_pid = None
        self.boot = None
        self.boot_args = None

    def query(self, name, timeout=300):
        result = self.t.run(QUERIES[name], timeout=timeout)
        self.count += 1
        (self.raw / f'{self.count:03d}-{name}.out').write_bytes(result.stdout or b'')
        return result

    def text(self, name, timeout=300):
        return (self.query(name, timeout).stdout or b'').decode(errors='replace')

    def save(self, rel, data):
        path = self.output / rel
        path.parent.mkdir(parents=True, exist_ok=True)
        if isinstance(data, (bytes, bytearray)):
            path.write_bytes(bytes(data))
        else:
            path.write_text(json.dumps(data, indent=2, default=str) + '\n')
        return path

    def record(self, name, title, status, evidence=None):
        self.steps.append({'step': name, 'title': title, 'status': status, 'evidence': evidence})
        print(f'[{status:>7}] {name}: {title}', flush=True)

    def windowserver_cpu(self):
        try:
            return parse_windowserver_cpu(self.text('windowserver-cpu', 60)), None
        except (FormatError, ValueError) as error:
            return None, str(error)

    def prechecks(self):
        checks = []

        def add(check, ok, value, details=None):
            checks.append({'check': check, 'pass': bool(ok), 'value': value, 'details': details})

        lease_text = self.text('lease').strip()
        try:
            holder = json.loads(lease_text).get('holder') if lease_text else None
        except ValueError:
            holder = '<unreadable>'
        add('RUN-LEASE', holder == self.args.lease_holder, holder, f'lease must be held by {self.args.lease_holder}')
        boot = self.tool['read_boot_args'](self.t)
        self.boot_args = boot
        tokens = boot['running'].split()
        mode = mode_of(self.args)
        missing, conflicts = boot_args_view(tokens, mode)
        add('RUN-BOOTARGS-DISPLAY', not missing, boot['running'],
            f'{mode} mode needs {" ".join(missing) or "nothing more"} (the kext declines in probe without them)')
        if mode in XE_MODES:
            add('RUN-BOOTARGS-NO-XE', XE_ARM not in tokens or XE_CONTRACT in tokens, boot['running'],
                f'bigsurfxe=1 only together with {XE_CONTRACT} (#102 contract)')
            add('RUN-BOOTARGS-TLBTO-NOTE', True, [t for t in tokens if t.split('=', 1)[0] == TLBTO],
                'tlbto_us tokens of this boot (kept or dropped by stage-display.py --tlbto)')
        else:
            add('RUN-BOOTARGS-NO-XE', XE_ARM not in tokens, boot['running'], 'a display boot never carries bigsurfxe=1')
        add('RUN-BOOTARGS-NO-V', '-v' not in tokens, boot['running'], 'no -v (#36: verbose console drawing)')
        add('RUN-BOOTARGS-NO-CONFLICT', not conflicts, conflicts,
            f'no display arguments of another mode for {mode} (the binary declines with them)')
        if boot['nvram'] is not None and boot['nvram'].split() != tokens:
            add('RUN-BOOTARGS-NVRAM-NOTE', True, boot['nvram'], 'NVRAM boot-args differ from this boot (next boot only)')
        try:
            clock = parse_uptime(self.text('clock'))
            self.boot = clock
            add('RUN-UPTIME', clock['uptime_s'] >= UPTIME_MIN_S, clock['uptime_s'], f'uptime >= {UPTIME_MIN_S} s')
        except FormatError as error:
            add('RUN-UPTIME', False, None, str(error))
        pm = parse_pmset(self.text('pmset'))
        add('RUN-PMSET', pm['displaysleep'] == 0 and pm['sleep'] == 0, pm, 'pmset -g displaysleep 0 and sleep 0 '
                                                                           '(sleep/wake is not part of #44)')
        held = self.text('display-assertion').strip()
        add('RUN-SCREENSAVER', held.isdigit() and int(held) > 0, held,
            'PreventUserIdleDisplaySleep assertion held (caffeinate -d from surface.py), so the idle screen saver and lock do not start')
        cpu, why = self.windowserver_cpu()
        if cpu is None:
            add('RUN-WINDOWSERVER-IDLE', False, None, why or 'WindowServer not running')
        else:
            busy = max(cpu['mean'], cpu['cputime_percent'])
            add('RUN-WINDOWSERVER-IDLE', busy < WINDOWSERVER_CPU_LIMIT, busy,
                dict(cpu, limit=WINDOWSERVER_CPU_LIMIT, rule='max(mean %cpu, cputime delta) over 5 s'))
            self.ws_pid = cpu['pid']
        if getattr(self.args, 'aux_inert', False):
            checks += self.aux_guards()
        return checks

    def aux_guards(self):
        """tools/stage-auxkc.py's kmutil guards (read-only, no kmutil), by its own predicates: no measurement
        process, BigSurfXe not busy (its XE_BUSY states), no other kext tool."""
        aux = aux_tool()
        measurement, readers = aux['processes_live'](self.text('processes'))
        state = aux['xe_state'](self.query('xe-service').stdout or b'')
        checks = [{'check': 'RUN-NO-MEASUREMENT', 'pass': not measurement, 'value': measurement,
                   'details': 'no measurement live (a kmutil call would land in its trace)'},
                  {'check': 'RUN-NO-XE-STAGE', 'pass': aux['xe_settled'](state), 'value': state,
                   'details': 'BigSurfXe is not running, gated, quarantined, suspending or resuming, and its state '
                              'is readable'},
                  {'check': 'RUN-NO-CONFIG-READER', 'pass': not readers, 'value': readers,
                   'details': 'no other kmutil/kext*/system_profiler running'}]
        self.aux_checked = all(c['pass'] for c in checks)
        return checks

    def ioreg(self, name, label):
        data = self.query(name).stdout or b''
        self.save(f'{label}/{name}.plist', data)
        try:
            return parse_ioreg_entries(data), None
        except FormatError as error:
            return None, str(error)

    def capture(self):
        """The read-only evidence; parsed views saved as capture.json."""
        out = {}
        names = ['bigsurf-framebuffer', 'probe-service', 'early-service', 'iondrv', 'framebuffers', 'gfx0']
        for name in names + (['xe-service'] if mode_of(self.args) in XE_MODES else []):
            out[name], out[f'{name}_error'] = self.ioreg(name, 'capture')
        if getattr(self.args, 'aux_inert', False):
            if getattr(self, 'aux_checked', None) is None:   # --collect: no prechecks ran
                out['aux_guards'] = self.aux_guards()
            out['aux_guarded'] = bool(self.aux_checked)
            for name in ('aux-loaded', 'aux-unloaded'):
                if self.aux_checked:
                    text = self.text(name)
                    self.save(f'capture/{name}.txt', text.encode())
                    out[name] = aux_tool()['bundle_ids'](text)
                else:
                    out[name] = None
        self.save('capture/ioreg-summary.txt', self.query('ioreg-summary').stdout or b'')
        cpu, why = self.windowserver_cpu()
        out['windowserver_cpu'], out['windowserver_cpu_error'] = cpu, why
        if self.ws_pid is None and cpu:
            self.ws_pid = cpu['pid']
        self.save('capture/windowserver-defaults.txt', self.query('windowserver-defaults').stdout or b'')
        profiler = self.query('system-profiler', 300).stdout or b''
        self.save('capture/system-profiler.json', profiler)
        try:
            out['profiler'], out['profiler_error'] = parse_profiler(profiler.decode(errors='replace')), None
        except FormatError as error:
            out['profiler'], out['profiler_error'] = None, str(error)
        show = self.query('log-show', 900)
        self.save('log-show.ndjson', show.stdout or b'')
        out['log_show_exit'] = show.returncode
        out['log'] = parse_log_ndjson((show.stdout or b'').decode(errors='replace'))
        self.record('capture', 'registry, system_profiler, WindowServer, log show (read-only)', 'pass',
                    evidence='capture/')
        return out

    def liveness(self):
        live = {'windowserver_pid_before': self.ws_pid}
        pid_text = self.text('windowserver-pid').split()
        live['windowserver_pid_after'] = int(pid_text[0]) if pid_text and pid_text[0].isdigit() else None
        entries, error = self.ioreg('bigsurf-framebuffer', 'after')
        live['framebuffers_after'] = None if entries is None else \
            sum(1 for e in entries if entry_class(e) == CLASS)
        live['framebuffers_after_error'] = error
        if mode_of(self.args) in ('probe', 'ram-early') + XE_MODES + FB_MODES:
            service, cls = ('probe-service', PROBE_CLASS) if mode_of(self.args) == 'probe' else \
                ('early-service', EARLY_CLASS)
            entries, error = self.ioreg(service, 'after')
            live['probe_after'] = None if entries is None else \
                sum(1 for e in entries if entry_class(e) == cls)
            entries, error2 = self.ioreg('iondrv', 'after')
            live['iondrv_after'] = None if entries is None else \
                sum(1 for e in entries if entry_class(e) == 'IONDRVFramebuffer')
            live['probe_after_error'] = error or error2
        echo = self.query('echo')
        live['ssh'] = echo.returncode == 0 and (echo.stdout or b'').strip() == b'bigsurf-display-alive'
        return live


def mode_of(args):
    mode = getattr(args, 'mode', None)
    if mode not in ALL_MODES:
        raise SystemExit(f'--mode {mode!r}: one of {", ".join(ALL_MODES)}')
    if getattr(args, 'aux_inert', False) and mode != 'ram-early':
        raise SystemExit('--aux-inert belongs to --mode ram-early (#44 H1: installed, no bigsurf-display=2)')
    return mode


def boot_args_view(tokens, mode):
    """(missing required tokens, conflicting tokens) of a running boot-args list for `mode`."""
    names = [t.split('=', 1)[0] for t in tokens]

    def display(token):
        return any(token.split('=', 1)[0].startswith(p) for p in CONFLICTING_PREFIXES)

    windows = {t for t in tokens if t.split('=', 1)[0] in WINDOW_ARGS}
    window_missing = [f'{w}=...' for w in WINDOW_ARGS if w not in names]
    if mode == 'probe':
        levels = [t for t in tokens if t in (f'{PROBE_ARG}=1', f'{PROBE_ARG}=2')]
        missing = ([] if len(levels) == 1 else [f'{PROBE_ARG}=1|2 (once)']) + window_missing
        allowed = set(levels) | windows
        conflicts = [t for t in tokens if t not in allowed and
                     (t.split('=', 1)[0] == 'bigsurf-display' or display(t))]
        return missing, conflicts
    if mode in XE_MODES:
        fb = [FB_ARM] if mode in FB_MODES else []
        missing = ([] if RAM_ARM in tokens else [RAM_ARM]) + window_missing + \
            [t for t in [XE_ARM, XE_CONTRACT] + fb if t not in tokens]
        allowed = {RAM_ARM, XE_CONTRACT} | windows | set(fb)
        conflicts = [t for t in tokens if t not in allowed and
                     (t.split('=', 1)[0] == 'bigsurf-display' or display(t))]
        return missing, conflicts
    if mode in ('ram-early', 'ram-early-fb'):
        fb = [FB_ARM] if mode in FB_MODES else []
        missing = ([] if RAM_ARM in tokens else [RAM_ARM]) + window_missing + [t for t in fb if t not in tokens]
        allowed = {RAM_ARM} | windows | set(fb)
        conflicts = [t for t in tokens if t not in allowed and
                     (t.split('=', 1)[0] == 'bigsurf-display' or display(t))]
        return missing, conflicts
    raise SystemExit(f'--mode {mode!r}: one of {", ".join(ALL_MODES)}')


def probe_level(boot_args):
    for token in ((boot_args or {}).get('running') or '').split():
        if token in (f'{PROBE_ARG}=1', f'{PROBE_ARG}=2'):
            return int(token[-1])
    return None


def expected_mode(args):
    """(width, height, source) from --expect-mode, else the kit manifest's firmware resolution, else None."""
    mode = parse_mode_text(getattr(args, 'expect_mode', None))
    if getattr(args, 'expect_mode', None) and mode is None:
        raise SystemExit(f'--expect-mode {args.expect_mode!r}: WIDTHxHEIGHT')
    if mode:
        return mode + ('--expect-mode',)
    kit = getattr(args, 'kit', None)
    if kit:
        manifest = json.loads((Path(kit) / 'manifest.json').read_text())
        res = manifest.get('firmware_resolution') or {}
        if res.get('width') and res.get('height'):
            return res['width'], res['height'], f'kit {manifest.get("name")} UEFI Output Resolution {res["value"]}'
    return None


def boot_window(boot_args):
    """(start, bytes) of the bigsurf-ggtt-start/-bytes tokens of this boot, None where absent or not a number."""
    values = {}
    for token in ((boot_args or {}).get('running') or '').split():
        name, _, value = token.partition('=')
        if name in WINDOW_ARGS:
            try:
                values[name] = int(value, 0)
            except ValueError:
                values[name] = None
    return tuple(values.get(name) for name in WINDOW_ARGS)


def verdict_rows(cap, live, expect, boot_mode, level=None, boot_args=None):
    if boot_mode == 'probe':
        return probe_rows(cap, live, level), None
    if boot_mode == 'ram-early':
        return early_rows(cap, live) + mode_rows(cap, expect) + (aux_rows(cap) if 'aux_guarded' in cap else []), None
    if boot_mode == 'ram-early-xe':
        return early_rows(cap, live) + mode_rows(cap, expect) + xe_contract_rows(cap, boot_args), None
    if boot_mode in FB_MODES:
        rows, view = fb_rows(cap, live, expect)
        rows = early_rows(cap, live, owner='fb') + mode_rows(cap, expect) + rows
        if boot_mode == 'ram-early-fb-xe':
            rows += xe_contract_rows(cap, boot_args)
        return rows, view
    raise SystemExit(f'--mode {boot_mode!r}: one of {", ".join(ALL_MODES)}')


def ram_property_rows(ram, memory_size):
    """PTE check, GGTT writes/barriers, underrun and PAT writes of BigSurfDisplayEarly."""
    rows = []
    pte = ram['inherited_pte']
    rows.append(('RAM-INHERITED-PTE', 'not-run' if pte is None else ('pass' if pte == 0 else 'fail'),
                 f'{RAM_INHERITED_PTE} {pte!r} (want 0: every PTE of the old plane maps the GOP stolen pages)'))
    writes, barriers = ram['writes'], ram['barriers']
    if not isinstance(writes, int) or not isinstance(barriers, int):
        rows.append(('RAM-GGTT-WRITES', 'not-run', f'{PENDING_PROPERTIES["writes"]}/{PENDING_PROPERTIES["barriers"]} '
                                                   f'not published ({writes!r}/{barriers!r})'))
    else:
        pages = -(-(memory_size or 0) // PAGE)
        ok = pages > 0 and writes >= pages and barriers >= writes // BARRIER_EVERY
        rows.append(('RAM-GGTT-WRITES', 'pass' if ok else 'fail',
                     f'{writes} PTE writes (want >= {pages} pages), {barriers} barriers '
                     f'(want >= {writes // BARRIER_EVERY}, one per {BARRIER_EVERY} writes)'))
    underrun = ram['underrun']
    if underrun is None:
        rows.append(('RAM-UNDERRUN', 'not-run', f'{PENDING_PROPERTIES["underrun"]} not published'))
    else:
        rows.append(('RAM-UNDERRUN', 'pass' if underrun in (0, 'none') else 'fail',
                     f'{PENDING_PROPERTIES["underrun"]} {underrun!r} (want 0: no FIFO underrun around the flip)'))
    pat = ram['pat_writes']
    if pat is None:
        rows.append(('RAM-PAT-WRITES', 'not-run', f'{PENDING_PROPERTIES["pat_writes"]} not published'))
    else:
        rows.append(('RAM-PAT-WRITES', 'pass' if isinstance(pat, int) and not isinstance(pat, bool) and 0 <= pat <= 2 else 'fail',
                     f'{pat!r} PAT writes (want 0..2: index 3 = 0x3c only where it read 0, one per GT)'))
    return rows


def early_rows(cap, live, owner='iondrv'):
    """The ram-early verdicts: the early class redirected, IONDRV the only framebuffer, on our range. With
    owner='fb' (#44) the framebuffer rows judge the owner instead of EARLY-IONDRV-OWNER, and LIVENESS-EARLY wants no
    IONDRVFramebuffer."""
    rows = []
    entries = cap['early-service']
    ours = [e for e in entries or [] if entry_class(e) == EARLY_CLASS]
    early = ours[0] if len(ours) == 1 else None
    if entries is None:
        rows.append(('EARLY-SERVICE', 'fail', f'ioreg: {cap["early-service_error"]}'))
    else:
        rows.append(('EARLY-SERVICE', 'pass' if early is not None else 'fail',
                     f'{len(ours)} {EARLY_CLASS} services (want exactly 1)'))
    if early is None:
        rows += [(name, 'fail', 'no early service') for name in
                 ('EARLY-REDIRECT', 'RAM-INHERITED-PTE', 'RAM-GGTT-WRITES', 'RAM-UNDERRUN', 'RAM-PAT-WRITES',
                  'EARLY-NDRV-RANGE')]
    else:
        state, result = early.get(RAM_STATE), number(early.get(RAM_RESULT))
        step = early.get(EARLY_PROPERTIES['failed_step'])
        ok = state == EARLY_DONE and result == 0 and step == 'none'
        rows.append(('EARLY-REDIRECT', 'pass' if ok else 'fail',
                     f'{RAM_STATE} {state!r} (want {EARLY_DONE!r}), {RAM_RESULT} {result!r} (want 0), '
                     f'{EARLY_PROPERTIES["failed_step"]} {step!r} (want \'none\')'))
        ram = {'inherited_pte': number(early.get(RAM_INHERITED_PTE))}
        ram.update({key: early.get(name) if isinstance(early.get(name), (str, bool)) else number(early.get(name))
                    for key, name in PENDING_PROPERTIES.items()})
        rows += ram_property_rows(ram, number(early.get(EARLY_PROPERTIES['bytes'])))
        picked, index = (number(early.get(EARLY_PROPERTIES[k])) for k in ('ndrv_range', 'device_index'))
        rows.append(('EARLY-NDRV-RANGE', 'pass' if isinstance(index, int) and picked == index else 'fail',
                     f'IOBootNDRV rule picked range {picked!r}, ours is {index!r}'))
    iondrv, all_fb, ours_fb = cap['iondrv'], cap['framebuffers'], cap['bigsurf-framebuffer']
    if owner != 'iondrv':
        pass
    elif iondrv is None or all_fb is None:
        rows.append(('EARLY-IONDRV-OWNER', 'fail', cap['iondrv_error'] or cap['framebuffers_error']))
    else:
        classes = sorted(entry_class(e) or '?' for e in all_fb)
        ok = len(iondrv) == 1 and classes == ['IONDRVFramebuffer'] and not ours_fb
        rows.append(('EARLY-IONDRV-OWNER', 'pass' if ok else 'fail',
                     f'{len(iondrv)} IONDRVFramebuffer; IOFramebuffer instances: {", ".join(classes) or "none"}; '
                     f'{len(ours_fb or [])} {CLASS}'))
    log = cap['log']
    if cap['log_show_exit'] != 0:
        rows.append(('LOG-NO-REFUSAL', 'fail', f'log show exit {cap["log_show_exit"]}'))
    else:
        rows.append(('LOG-NO-REFUSAL', 'fail' if log['failures'] else 'pass',
                     f'{len(log["lines"])} line(s) this boot; failures: {log["failures"][:5] or "none"}'))
    lines = [l['message'] for l in log['lines'] if 'early redirect state=' in l['message']]
    rows.append(('RAM-LOG-REDIRECT', 'pass' if any('early redirect state=redirected ' in m for m in lines)
                 else 'fail', f'redirect lines: {lines[:3] or "none"}'))
    if early is not None:
        findings = {k: v for k, v in early.items() if k.startswith('BigSurfRam')}
        rows.append(('EARLY-FINDINGS', 'info', json.dumps(findings, sort_keys=True, default=lambda v: v.hex()
                                                          if isinstance(v, (bytes, bytearray)) else str(v))))
    before, after = live['windowserver_pid_before'], live['windowserver_pid_after']
    rows.append(('LIVENESS-WINDOWSERVER', 'pass' if before and before == after else 'fail', f'pid {before} -> {after}'))
    want_iondrv = 1 if owner == 'iondrv' else 0
    rows.append(('LIVENESS-EARLY', 'pass' if live.get('probe_after') == 1 and live.get('iondrv_after') == want_iondrv
                 else 'fail', f'{live.get("probe_after")} {EARLY_CLASS}, {live.get("iondrv_after")} '
                              f'IONDRVFramebuffer at the end (want 1, {want_iondrv})'))
    rows.append(('LIVENESS-SSH', 'pass' if live['ssh'] else 'fail', 'second ssh round trip'))
    return rows


def parse_inherited(text):
    """BigSurfRamScanoutInherited "key=0x.. key=0x.." -> {key: int}."""
    out = {}
    for token in str(text or '').split():
        key, sep, value = token.partition('=')
        if sep:
            try:
                out[key] = int(value, 0)
            except ValueError:
                pass
    return out


def scaler_text(words):
    """The inherited pipe scaler 1 state, for the reason text."""
    ps, size = words.get('ps'), words.get('win-size')
    if ps is None:
        return 'scaler not published'
    if not ps & 0x80000000:
        return f'scaler off (ps {ps:#x})'
    return f'scaler on (ps {ps:#x}), window {size >> 16 if size is not None else "?"}x' \
           f'{size & 0xffff if size is not None else "?"} at {words.get("win-pos", 0):#x}'


def mode_rows(cap, expect):
    """#46: DisplayEarly's block, plane and pipe source match the expected GOP mode (none without one)."""
    if expect is None:
        return []
    width, height = expect[0], expect[1]
    early = [e for e in cap['early-service'] or [] if entry_class(e) == EARLY_CLASS]
    early = early[0] if len(early) == 1 else None
    if early is None:
        return [(name, 'fail', 'no early service') for name in ('EARLY-MAP-BYTES', 'EARLY-PLANE-SIZE', 'EARLY-PIPESRC')]
    rows = []
    need = -(-(width * 4 * height + EARLY_TAIL) // PAGE) * PAGE
    size = number(early.get(EARLY_PROPERTIES['bytes']))
    rows.append(('EARLY-MAP-BYTES', 'pass' if size == need else 'fail',
                 f'{EARLY_PROPERTIES["bytes"]} {size!r}, want {need:#x} for {width}x{height} ({expect[2]})'))
    words = parse_inherited(early.get(RAM_INHERITED))
    plane, stride = words.get('plane-size'), words.get('stride')
    if plane is None or stride is None:
        rows.append(('EARLY-PLANE-SIZE', 'not-run', f'{RAM_INHERITED} has no plane-size/stride (an older early '
                                                    'binary)'))
    else:
        want = ((height - 1) << 16) | (width - 1)
        ok = plane == want and stride * 64 == width * 4
        rows.append(('EARLY-PLANE-SIZE', 'pass' if ok else 'fail',
                     f'plane-size {plane:#x} (want {want:#x}), stride {stride:#x} x 64 = {stride * 64} '
                     f'(want {width * 4})'))
    source = words.get('pipesrc')
    if source is None:
        rows.append(('EARLY-PIPESRC', 'not-run', f'{RAM_INHERITED} has no pipesrc'))
    else:
        want = ((width - 1) << 16) | (height - 1)
        rows.append(('EARLY-PIPESRC', 'pass' if source == want else 'fail',
                     f'pipesrc {source:#x} (want {want:#x}); {scaler_text(words)}; htotal {words.get("htotal", 0):#x} '
                     f'vtotal {words.get("vtotal", 0):#x}'))
    return rows


def assigned_bars(gfx0):
    """{'BAR0': (base, size), 'BAR2': ...} from GFX0's PCI assigned-addresses (5 little-endian cells per entry
    on x86, as IOPCIFamily stores them: phys.hi with the register in its low byte, phys.mid, phys.lo, size.hi,
    size.lo; the Surface's reads 10 10 00 c2 20 00 00 00 00 00 00 14 ... for BAR0 0x2014000000)."""
    data = gfx0.get('assigned-addresses') if isinstance(gfx0, dict) else None
    if not isinstance(data, (bytes, bytearray)) or len(data) % 20:
        return {}
    bars = {}
    for i in range(0, len(data), 20):
        hi, mid, lo, size_hi, size_lo = struct.unpack('<5I', bytes(data[i:i + 20]))
        name = BAR_REGISTERS.get(hi & 0xff)
        if name:
            bars[name] = ((mid << 32) | lo, (size_hi << 32) | size_lo)
    return bars


def fb_rows(cap, live, expect):
    """#44 H2/H3: our BigSurfFramebuffer adopted DisplayEarly's RAM block and is the only framebuffer."""
    rows = []
    gfx0 = cap['gfx0'][0] if cap.get('gfx0') else None
    verdict = gfx0.get(FB_ADOPT) if gfx0 else None
    rows.append(('FB-ADOPT', 'pass' if verdict == 'adopted' else 'fail',
                 f'GFX0 {FB_ADOPT} {verdict!r} (want \'adopted\')'))
    entries = cap['bigsurf-framebuffer']
    ours = [e for e in entries or [] if entry_class(e) == CLASS]
    fb = ours[0] if len(ours) == 1 else None
    view = parse_framebuffer(fb) if fb is not None else None
    iondrv, all_fb = cap['iondrv'], cap['framebuffers']
    if entries is None or iondrv is None or all_fb is None or gfx0 is None:
        rows.append(('FB-SOLE', 'fail', cap.get('bigsurf-framebuffer_error') or cap.get('iondrv_error') or
                     cap.get('framebuffers_error') or cap.get('gfx0_error') or 'no GFX0 entry'))
    else:
        classes = sorted(entry_class(e) or '?' for e in all_fb)
        ids = {k: number(gfx0.get(k)) for k in PCI}
        kids = [entry_class(c) for c in children(gfx0)]
        ok = fb is not None and not iondrv and classes == [CLASS] and ids == PCI and CLASS in kids and \
            'IONDRVFramebuffer' not in kids
        rows.append(('FB-SOLE', 'pass' if ok else 'fail',
                     f'{len(ours)} {CLASS}, {len(iondrv)} IONDRVFramebuffer; IOFramebuffer instances: '
                     f'{", ".join(classes) or "none"}; GFX0 ids '
                     f'{json.dumps({k: (hex(v) if v is not None else None) for k, v in ids.items()})}, children '
                     f'{", ".join(c or "?" for c in kids)}'))
    props = {k: number(fb.get(v)) if fb else None for k, v in FB_PROPERTIES.items()}
    early = [e for e in cap['early-service'] or [] if entry_class(e) == EARLY_CLASS]
    early = early[0] if len(early) == 1 else {}
    timing = panel_timing(early.get(PANEL_TIMING))
    if view is None:
        rows.append(('FB-SERVICE', 'fail', f'{len(ours)} {CLASS} services (want exactly 1)'))
    else:
        problems = []
        if view['capability'] != FB_CAPABILITY:
            problems.append(f'BigSurfDisplayCapability {view["capability"]!r}, want {FB_CAPABILITY!r}')
        if timing == ():
            problems.append(f'{PANEL_TIMING} is malformed')
        elif timing is None:
            if view['zero_hz'] is not True:
                problems.append(f'IOFB0Hz {view["zero_hz"]!r}, want true when {PANEL_TIMING} is absent')
        elif view['zero_hz'] is not None or view['config_zero_hz'] is not None:
            problems.append(f'IOFB0Hz {view["zero_hz"]!r}/{view["config_zero_hz"]!r}, want absent with valid panel timing')
        if not view['memory_size'] or view['memory_size'] != props['bytes']:
            problems.append(f'IOFBMemorySize {view["memory_size"]!r}, want the aperture bytes {props["bytes"]!r}')
        timing_state = 'unknown timing, IOFB0Hz true' if timing is None else 'valid panel timing, IOFB0Hz absent'
        rows.append(('FB-SERVICE', 'fail' if problems else 'pass',
                     '; '.join(problems) or f'{FB_CAPABILITY}, IOFBMemorySize {view["memory_size"]:#x}, {timing_state}'))
    physical, size = number(early.get('BigSurfRamScanoutPhysical')), number(early.get(EARLY_PROPERTIES['bytes']))
    index = number(early.get(EARLY_PROPERTIES['device_index']))
    if view is None:
        rows.append(('FB-APERTURE', 'fail', 'no service'))
    else:
        bars = assigned_bars(gfx0)
        problems = []
        if props['aperture'] is None or props['aperture'] != physical:
            problems.append(f'aperture {props["aperture"]!r}, DisplayEarly physical {physical!r}')
        if props['bytes'] is None or props['bytes'] != size:
            problems.append(f'aperture bytes {props["bytes"]!r}, DisplayEarly bytes {size!r}')
        if props['range'] != index or index != FB_RANGE_INDEX:
            problems.append(f'range {props["range"]!r}, DisplayEarly range {index!r} (want both {FB_RANGE_INDEX})')
        inside = [name for name, (base, length) in bars.items() if props['aperture'] is not None and
                  props['bytes'] and props['aperture'] < base + length and base < props['aperture'] + props['bytes']]
        if inside:
            problems.append(f'aperture overlaps {", ".join(inside)} (the #36 hazard)')
        status = 'fail' if problems else ('not-run' if set(bars) != set(BAR_REGISTERS.values()) else 'pass')
        rows.append(('FB-APERTURE', status, '; '.join(problems) or
                     (f'{props["aperture"]:#x}+{props["bytes"]:#x} = DisplayEarly\'s RAM block, range {index}; '
                      + ('outside ' + ', '.join(f'{n} {b:#x}+{l:#x}' for n, (b, l) in sorted(bars.items()))
                         if status == 'pass' else 'GFX0 assigned-addresses BAR0/BAR2 not readable'))))
    mode = None
    if view is None:
        rows.append(('FB-MODE', 'fail', 'no service'))
    else:
        modes = view['modes']
        mode = modes[0] if len(modes) == 1 and 'error' not in modes[0] else None
        if mode is None:
            rows.append(('FB-MODE', 'fail', f'IOFBConfig IOFBModes {modes!r} (want the one inherited mode)'))
        else:
            ok = (mode['id'] == INHERITED_MODE and mode['max_depth_index'] == 0 and
                  mode['flags'] & MODE_FLAGS == MODE_FLAGS)
            rows.append(('FB-MODE', 'pass' if ok else 'fail',
                         f'ID {mode["id"]} {mode["width"]}x{mode["height"]} maxDepthIndex {mode["max_depth_index"]} '
                         f'flags {mode["flags"]:#x} (want ID {INHERITED_MODE}, depth 0, flags & {MODE_FLAGS:#x})'))
    if mode is None:
        rows.append(('FB-CONSOLE', 'fail', 'no mode'))
    elif expect is None:
        rows.append(('FB-CONSOLE', 'not-run', f'{mode["width"]}x{mode["height"]}; no --expect-mode or --kit'))
    else:
        need = mode['width'] * mode['height'] * 4
        ok = (mode['width'], mode['height']) == expect[:2] and (props['bytes'] or 0) >= need
        rows.append(('FB-CONSOLE', 'pass' if ok else 'fail',
                     f'{mode["width"]}x{mode["height"]}, want {expect[0]}x{expect[1]} ({expect[2]}); aperture '
                     f'{props["bytes"]!r} >= {need} (32-bit pixels)'))
    if view is None:
        rows.append(('FB-WINDOWSERVER', 'fail', 'no service'))
    else:
        ws = [c for c in view['user_clients'] if 'WindowServer' in str(c['creator'] or '')]
        rows.append(('FB-WINDOWSERVER', 'pass' if ws else 'fail', f'user clients {json.dumps(view["user_clients"])}'))
    profiler = cap.get('profiler')
    if profiler is None:
        rows.append(('FB-PROFILER', 'info', f'system_profiler: {cap.get("profiler_error")}'))
    elif not [d for d in profiler['displays'] if d['width']]:
        rows.append(('FB-PROFILER', 'info', f'no display resolution reported; GPUs {json.dumps(profiler["gpus"])}'))
    else:
        sizes = {(d['width'], d['height']) for d in profiler['displays'] if d['width']}
        want = (mode['width'], mode['height']) if mode else None
        rows.append(('FB-PROFILER', 'pass' if want and sizes == {want} else 'fail',
                     f'reported {sorted(sizes)}, mode {want}'))
    if mode is None:
        rows.append(('FB-NATIVE', 'fail', 'no mode'))
    elif timing == ():
        rows.append(('FB-NATIVE', 'fail', f'{PANEL_TIMING} is malformed'))
    else:
        active = None if timing is None else (timing[1], timing[5])
        want = active is not None and (mode['width'], mode['height']) == active
        flags = mode['flags'] & NATIVE_FLAGS
        expected_flags = NATIVE_FLAGS if want else 0
        expected_refresh = 0 if timing is None else (timing[0] << 16) // (timing[2] * timing[6])
        ok = flags == expected_flags and mode['refresh_1616'] == expected_refresh
        rows.append(('FB-NATIVE', 'pass' if ok else 'fail',
                     f'mode {mode["width"]}x{mode["height"]}, panel active {active!r}: '
                     f'Native|ValidForHiRes flags {flags:#x} (want {expected_flags:#x}), '
                     f'refresh {mode["refresh_1616"]:#x} (want {expected_refresh:#x})'))
    rows.append(('LIVENESS-FRAMEBUFFER', 'pass' if live['framebuffers_after'] == 1 else 'fail',
                 f'{live["framebuffers_after"]} {CLASS} at the end'))
    return rows, view


def aux_rows(cap):
    """#44 H1: org.bigsurf.Display sits in the AuxKC and stayed inert (IONDRV unchanged: EARLY-IONDRV-OWNER)."""
    rows = []
    bundle = aux_tool()['BUNDLE_ID']
    if not cap['aux_guarded']:
        rows.append(('AUX-IN-COLLECTION', 'not-run', 'kmutil not run: a guard failed at capture time'))
    else:
        loaded, unloaded = bundle in cap['aux-loaded'], bundle in cap['aux-unloaded']
        rows.append(('AUX-IN-COLLECTION', 'pass' if loaded or unloaded else 'fail',
                     f'{bundle} in kmutil showloaded --collection aux: loaded {loaded}, unloaded {unloaded}'))
    gfx0 = cap['gfx0'][0] if cap.get('gfx0') else None
    ours = [e for e in cap['framebuffers'] or [] if entry_class(e) in (CLASS, 'BigSurfFramebuffer')]
    verdict = gfx0.get(FB_ADOPT) if gfx0 else '<no GFX0>'
    ok = gfx0 is not None and cap['framebuffers'] is not None and cap['bigsurf-framebuffer'] is not None and not ours and verdict is None
    rows.append(('AUX-INERT', 'pass' if ok else 'fail',
                 f'{len(ours)} {CLASS}; GFX0 {FB_ADOPT} {verdict!r} (want none: probe declined without {FB_ARM})'))
    return rows


def xe_contract_rows(cap, boot_args):
    """The #102 rows of ram-early-xe: DisplayEarly's contract facts, its window and BigSurfXe armed-idle."""
    rows = []
    ours = [e for e in cap['early-service'] or [] if entry_class(e) == EARLY_CLASS]
    early = ours[0] if len(ours) == 1 else None
    names = XE_CONTRACT_PROPERTIES
    if early is None:
        rows += [(name, 'fail', 'no early service') for name in ('EARLY-XE-CONTRACT', 'EARLY-XE-WINDOW')]
    else:
        opened, contract = early.get(names['open']), number(early.get(names['contract']))
        idle, pat = early.get(names['idle']), number(early.get(names['pat_index']))
        problems = []
        if opened != 'yielded':
            problems.append(f'{names["open"]} {opened!r} (want \'yielded\')')
        if contract != 1:
            problems.append(f'{names["contract"]} {contract!r} (want 1)')
        if idle is not True:
            problems.append(f'{names["idle"]} {idle!r} (want true)')
        if pat is None:
            problems.append(f'{names["pat_index"]} not published')
        rows.append(('EARLY-XE-CONTRACT', 'fail' if problems else 'pass',
                     '; '.join(problems) or f'yielded, contract 1, power idle, PAT index {pat}'))
        base, size = number(early.get(names['window_base'])), number(early.get(names['window_bytes']))
        gpu, ram = number(early.get(names['gpu'])), number(early.get(EARLY_PROPERTIES['bytes']))
        want = boot_window(boot_args)
        problems = []
        if None in want:
            problems.append(f'boot-arg window {want} not both given')
        elif (base, size) != want:
            problems.append(f'published window {base!r}+{size!r}, boot-arg window {want[0]:#x}+{want[1]:#x}')
        if not all(isinstance(v, int) for v in (base, size, gpu, ram)) or not ram or \
                gpu < base or gpu + ram > base + size:
            problems.append(f'RAM block {gpu!r}+{ram!r} not inside the published window {base!r}+{size!r}')
        rows.append(('EARLY-XE-WINDOW', 'fail' if problems else 'pass', '; '.join(problems) or
                     f'window {base:#x}+{size:#x} = boot args; RAM block {gpu:#x}+{ram:#x} inside'))
    entries = cap.get('xe-service')
    xe = [e for e in entries or [] if entry_class(e) == XE_CLASS]
    if entries is None:
        rows.append(('EARLY-XE-SERVICE', 'fail', f'ioreg: {cap.get("xe-service_error")}'))
    else:
        state = xe[0].get('BigSurfXeState') if len(xe) == 1 else None
        rows.append(('EARLY-XE-SERVICE', 'pass' if state == 'armed-idle' else 'fail',
                     f'{len(xe)} {XE_CLASS} service(s), BigSurfXeState {state!r} (want one, armed-idle before '
                     'any stage)'))
    lines = [l['message'] for l in cap['log']['lines'] if 'early xe contract' in l['message']]
    rows.append(('RAM-LOG-XE-CONTRACT', 'pass' if any('early xe contract open=yielded ' in m for m in lines)
                 else 'fail', f'contract lines: {lines[:3] or "none"}'))
    return rows


def probe_rows(cap, live, level):
    """The probe-mode verdicts: the K5 class reported, IONDRV still the framebuffer, nothing taken over."""
    rows = []
    entries = cap['probe-service']
    ours = [e for e in entries or [] if entry_class(e) == PROBE_CLASS]
    probe = ours[0] if len(ours) == 1 else None
    names = PROBE_PROPERTIES
    if entries is None:
        rows.append(('PROBE-SERVICE', 'fail', f'ioreg: {cap["probe-service_error"]}'))
    elif probe is None:
        rows.append(('PROBE-SERVICE', 'fail', f'{len(ours)} {PROBE_CLASS} services (want exactly 1)'))
    else:
        got = number(probe.get(names['level']))
        rows.append(('PROBE-SERVICE', 'pass' if level is not None and got == level else 'fail',
                     f'one {PROBE_CLASS}, {names["level"]} {got!r}, boot-arg level {level!r}'))
    iondrv, all_fb, ours_fb = cap['iondrv'], cap['framebuffers'], cap['bigsurf-framebuffer']
    if iondrv is None or all_fb is None:
        rows.append(('PROBE-BASELINE-OWNER', 'fail', cap['iondrv_error'] or cap['framebuffers_error']))
    else:
        classes = sorted(entry_class(e) or '?' for e in all_fb)
        ok = len(iondrv) == 1 and classes == ['IONDRVFramebuffer'] and not ours_fb
        rows.append(('PROBE-BASELINE-OWNER', 'pass' if ok else 'fail',
                     f'{len(iondrv)} IONDRVFramebuffer; IOFramebuffer instances: {", ".join(classes) or "none"}; '
                     f'{len(ours_fb or [])} {CLASS}'))
    if probe is None:
        rows.append(('PROBE-RESULT', 'fail', 'no probe service'))
    else:
        state, result = probe.get(names['state']), number(probe.get(names['result']))
        rows.append(('PROBE-RESULT', 'pass' if state == PROBE_DONE and result == 0 else 'fail',
                     f'{names["state"]} {state!r} (want {PROBE_DONE!r}), {names["result"]} {result!r} (want 0)'))
    if level == 2:
        if probe is None:
            rows.append(('PROBE-EXERCISE', 'fail', 'no probe service'))
        else:
            state, result = probe.get(names['exercise']), number(probe.get(names['exercise_result']))
            rows.append(('PROBE-EXERCISE', 'pass' if state == PROBE_DONE and result == 0 else 'fail',
                         f'{names["exercise"]} {state!r} (want {PROBE_DONE!r}), {names["exercise_result"]} '
                         f'{result!r} (want 0)'))
    if probe is not None:
        findings = {k: v for k, v in probe.items() if k.startswith(PROBE_FINDINGS_PREFIX)}
        rows.append(('PROBE-FINDINGS', 'info', json.dumps(findings, sort_keys=True, default=lambda v: v.hex()
                                                          if isinstance(v, (bytes, bytearray)) else str(v))))
    log = cap['log']
    if cap['log_show_exit'] != 0:
        rows.append(('LOG-NO-REFUSAL', 'fail', f'log show exit {cap["log_show_exit"]}'))
    else:
        rows.append(('LOG-NO-REFUSAL', 'fail' if log['failures'] else 'pass',
                     f'{len(log["lines"])} line(s) this boot; failures: {log["failures"][:5] or "none"}'))
    before, after = live['windowserver_pid_before'], live['windowserver_pid_after']
    rows.append(('LIVENESS-WINDOWSERVER', 'pass' if before and before == after else 'fail', f'pid {before} -> {after}'))
    rows.append(('LIVENESS-PROBE', 'pass' if live.get('probe_after') == 1 and live.get('iondrv_after') == 1
                 else 'fail', f'{live.get("probe_after")} {PROBE_CLASS}, {live.get("iondrv_after")} '
                              'IONDRVFramebuffer at the end'))
    rows.append(('LIVENESS-SSH', 'pass' if live['ssh'] else 'fail', 'second ssh round trip'))
    return rows


def remote(args, transport=None, tool=None):
    """One #44 evidence run; returns (exit code, summary). 0 pass, 1 not pass, 3 refused by prechecks."""
    if args.output.exists():
        raise SystemExit(f'output must not exist: {args.output}')
    expect = expected_mode(args)
    output = args.output.resolve()
    output.mkdir(parents=True)
    if tool is None:
        tool = runpy.run_path(str(ROOT / 'tools/stage-xe.py'))
    if transport is None:
        transport = tool['make_transport'](args.host, args.access)
    run = Remote(output, args, transport, tool)
    started = time.monotonic()
    rows, checks, refused = [], [], False
    if not args.collect:
        checks = run.prechecks()
        failed = [c for c in checks if not c['pass']]
        hard = [c['check'] for c in failed if c['check'] in NOT_OVERRIDABLE]
        forced = bool(args.force_precheck) and not hard
        for check in failed:
            check['forced'] = forced
        run.save('prechecks.json', checks)
        status = 'pass' if not failed else ('forced' if forced else 'fail')
        rows.append(('RUN-PRECHECKS', status, f'{len(checks) - len(failed)}/{len(checks)} passed'
                     + (f'; failed: {", ".join(c["check"] for c in failed)}' if failed else '')
                     + (f'; not overridable: {", ".join(hard)}' if hard and args.force_precheck else '')))
        run.record('prechecks', '#44 run conditions', status, evidence='prechecks.json')
        refused = bool(failed) and not forced
    if refused:
        return finish(run, args, rows, checks, None, None, None, started, refused=True, expect=expect)
    cap = run.capture()
    live = run.liveness()
    if args.collect:
        live['boot_args'] = run.boot_args = tool['read_boot_args'](run.t)
        live['lease'] = run.text('lease').strip()
        live['panics'] = run.text('panics').split()
    run.save('liveness.json', live)
    if run.boot_args is None:
        run.boot_args = tool['read_boot_args'](run.t)
    verdicts, view = verdict_rows(cap, live, expect, mode_of(args), probe_level(run.boot_args), run.boot_args)
    rows += verdicts
    return finish(run, args, rows, checks, cap, live, view, started, expect=expect)


def finish(run, args, rows, checks, cap, live, view, started, refused=False, expect=None):
    table = [{'check': c, 'status': s, 'step': 'remote', 'reason': r} for c, s, r in rows]
    judged = [r for r in table if r['status'] != 'info']
    passed = not refused and bool(judged) and all(r['status'] in ('pass', 'forced') for r in judged)
    code = 3 if refused else (0 if passed else 1)
    summary = {'passed': passed, 'refused_by_prechecks': refused, 'collect': bool(args.collect),
               'mode': mode_of(args),
               'forced_prechecks': [c['check'] for c in checks if c.get('forced')],
               'run_conditions_met': bool(checks) and all(c['pass'] for c in checks),
               'expected_mode': list(expect) if expect else None,
               'hardware_qualified': False, 'host': run.t.host,
               'steps': run.steps, 'acceptance': table}
    record = dict(summary, schema=1, tool='tools/test-display-remote.py', argv=sys.argv,
                  elapsed_s=round(time.monotonic() - started, 3), prechecks=checks,
                  uptime=run.boot, boot_args=run.boot_args, framebuffer=view,
                  capture={k: v for k, v in (cap or {}).items()
                           if k not in ('bigsurf-framebuffer', 'probe-service', 'early-service', 'iondrv',
                                        'framebuffers', 'gfx0', 'xe-service')},
                  liveness=live, limitations=LIMITATIONS)
    record['evidence_sha256'] = {str(p.relative_to(run.output)): sha256(p)
                                 for p in sorted(run.output.rglob('*')) if p.is_file()}
    (run.output / 'report.json').write_text(json.dumps(record, indent=2, default=str) + '\n')
    (run.output / 'summary.json').write_text(json.dumps(summary, indent=2, default=str) + '\n')
    lines = [f'BigSurfDisplay {mode_of(args)} remote{" collect" if args.collect else ""} on {run.t.host} -> '
             f'{run.output}',
             f'passed={passed} refused={refused} run_conditions_met={summary["run_conditions_met"]} '
             'hardware_qualified=false', '', 'Prechecks:']
    lines += [f'  {"pass" if c["pass"] else ("forced" if c.get("forced") else "FAIL"):6} {c["check"]:26} '
              f'{json.dumps(c["value"], default=str)}' for c in checks]
    lines += ['', 'Verdicts:'] + [f'  {r["status"]:8} {r["check"]:22} {r["reason"]}' for r in table]
    if not refused and not args.collect:
        lines += ['', 'Owner visual checks (record the answers with this directory)']
    (run.output / 'summary.txt').write_text('\n'.join(lines) + '\n')
    print('\n'.join(lines))
    return code, summary


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--output', type=Path, required=True, help='new directory for evidence')
    parser.add_argument('--host', help='ssh target (default user@host from private/surface-access.json)')
    parser.add_argument('--access', type=Path, default=ROOT / 'private/surface-access.json')
    parser.add_argument('--lease-holder', default='C')
    parser.add_argument('--mode', choices=ALL_MODES, required=True,
                        help='ram-early (#36 R2-B early redirect), probe (#36 K5 probe-only), ram-early-xe (#102 '
                             'with BigSurfXe), ram-early-fb (#44 H2) or ram-early-fb-xe (#44 H3)')
    parser.add_argument('--aux-inert', action='store_true',
                        help='ram-early only (#44 H1): org.bigsurf.Display is in the AuxKC; adds the AUX rows '
                             '(kmutil, guarded)')
    parser.add_argument('--kit', type=Path, help='the prepare-display-kit.py output installed for this boot '
                                                 '(expected mode from its firmware resolution)')
    parser.add_argument('--expect-mode', help='WIDTHxHEIGHT of the inherited firmware mode (overrides --kit)')
    parser.add_argument('--collect', action='store_true',
                        help='no prechecks: capture and judge whatever is there (after a black screen or hang)')
    parser.add_argument('--force-precheck', action='store_true',
                        help='capture although a run condition failed (never the lease or bigsurfxe=1)')
    args = parser.parse_args(argv)
    code, _ = remote(args)
    return code


if __name__ == '__main__':
    raise SystemExit(main())
