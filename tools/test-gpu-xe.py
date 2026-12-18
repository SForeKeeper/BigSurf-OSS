#!/usr/bin/env python3
"""BigSurfXe host acceptance (D0) and the v1 log/registry parser.

`host` runs the D0 checks in order and writes one evidence directory:
preflight-xe (inputs, firmware), vendor-xe verify (T-PROV) and one populate
into a scratch copy (idempotence), fork-xe apply/check on a scratch copy (T-FORK
presence), optionally two build-xe runs (T-REPRO) with the audit-xe and
dependency gate results of the first build read from its build.json, every
kexts/BigSurfXe/tests/*/suites.json suite and every
tools/tests/test_*xe*.py. A child `python3 -I` loads the tools
with runpy and calls their functions; a tool or function that does not
exist yet is reported as "missing", not as a failure.

The parser half (parse_log_line, parse_ioreg, stage_verdict, ...) is the
contract reader for `BigSurfXe: v1` log lines, debug.bigsurfxe_* sysctl
strings and the BigSurfXe IORegistry dictionaries.

`remote` (D1) runs one stage on the Surface over ssh: it checks the run
conditions as named prechecks (refusing the stage unless every failed one is
named with --force-precheck RUN-NAME; RUN-LEASE, RUN-BOOTARGS-* and RUN-RAM-SCANOUT never), the
sysctl request through tools/stage-xe.py, polling, then the registry, sysctls,
`log show` and the kext log ring before/after, parsed into report.json with the
same verdict-table shape as `host`. --wait-uptime N first waits (10 s polls, at
most 10 min) until the Surface has been up N s; --stage A-B (within 1-5) runs
the stages in order into <output>-sA ... -sB and stops at the first non-pass.
`--stage collect` also copies the *.panic reports (also in Retired/) of the last 48 h that
an optional --since <evidence dir> does not hold into <output>/panics/. Collect
and every stage's after-capture also save `dmesg` (root on macOS: sudo -S with
the stored password, as the sysctl writes) as dmesg.txt and list its xe/DRM/GuC/
reset lines in summary.txt (XE-DMESG, info only); stage and uapi runs list the
kext ring's `BigSurfXe: kmsg` lines, xe/LinuxKPI messages at notice level and
above (XE-KMSG, info only; fork edit E-LKPI-KMSG). `host`
never contacts the Surface; neither subcommand loads, signs or installs a kext.

Open the userspace window only after D1 stages 1-5 passed in the same boot:
`remote --uapi open` writes debug.bigsurfxe_uapi=1 under the same prechecks plus RUN-D1-STAGE5-PASSED and
RUN-KIT-PROFILE-D2, polls until the window is open, records the counters (debug.bigsurfxe_uapi_stats), the
/dev/dri nodes and BigSurfXeAccel (parse_accel) and writes window.json, the baseline of every later D2 step in
that boot. `uapi --test xe|vk --window <open dir> --userland <kit> [--sandboxed] -- ARGS` runs bsxe-xe or bsxe-vk
from the kit stage-xe.py push-userland copied to ~/bigsurf-xe/<kit id>/, streams the kernel log during the run,
reads the counters before and after and applies leak_rule. `remote --uapi close --window <open dir>`
closes the window and checks quiet, nodes and accelerator gone, the window-long leak rule, crit-over-1ms and
config reads. Stage 6 follows as `remote --stage 6`.

For IGT and Vulkan CTS on an everyday boot, omit --window. The suites use
the already-open uAPI. Counter snapshots cover all desktop clients. Fatal
counter changes still fail the run. Per-process leak accounting needs an isolated window.

Use `remote --ram-scanout` (and `uapi --ram-scanout`) for the combined boot (#102)
with DisplayEarly's RAM scanout (tools/stage-display.py --mode ram-early-xe). RUN-BOOTARGS-TLBTO is not checked
(tlbto_us=0 may be kept or dropped); RUN-BOOTARGS-RAM-XE wants bigsurf-ram=3, bigsurf-ram-xe=1 and the GGTT window,
and bigsurf-ram*, bigsurf-ggtt-* (bigsurf-ram-xe included) stop counting as conflicts. RUN-RAM-SCANOUT (never
forced) reads BigSurfDisplayEarly: redirected, step done, result 0, ProviderOpen yielded, Contract 1, PowerIdle,
PatIndex, the window equal to the boot-arg window and the RAM block inside it, and gt-resets 0 in BigSurfXeUapi
(a d2 kit). After each stage RAM-SCANOUT-STAGE checks gt-resets 0 and the stage's keys: S2 ram-scanout=redirected
with ram-gpu/-bytes/-pat-index equal to DisplayEarly's, scan-full=1 (ggtt-scan requested-full=0: --scan-full is
refused), pat-xe-match=1, tlbto-guard=ram; S3, S4, S5, R and U close pat-gt-/pat-media-mismatches 0; S6 pat-hold=ok;
scanout=ok from S2 on. None of these keys exist in a D1 boot.
"""
import argparse
import hashlib
import io
import json
import os
from pathlib import Path
import plistlib
import posixpath
import re
import runpy
import shlex
import shutil
import struct
import subprocess
import sys
import tarfile
import time

ROOT = Path(__file__).resolve().parents[1]
KEXT_REL = Path('kexts/BigSurfXe')

# ---------------------------------------------------------------------------
# The driver formats v1 records in glue/core/LogLine.cpp.

LOG_PREFIX = 'BigSurfXe: v1 '
LOG_MAX_BYTES = 900
CORE_FIELDS = ('seq', 't_ms', 'stage', 'ev', 'rc')
# Strict parsing rejects names outside the driver's kEventNames table.
EVENTS = frozenset(('arm', 'guard', 'begin', 'step', 'gate', 'end', 'scanout', 'wdog', 'late',
                    'irq-first', 'handback', 'abort', 'cfg-slow', 'cfg-refused', 'refused', 'gfx0-busy',
                    'uapi-open', 'uapi-close', 'uapi-overrun', 'uapi-refused'))
# UapiGate::noteRefused numbers the first eight distinct refused command words
# per boot. bsxe_devfs.cpp logs each once with its sequence number and negative errno.
EVENT_REQUIRED = {'cfg-slow': ('reg', 'width', 'rw', 'us', 'tag'), 'uapi-refused': ('cmd', 'n')}
UAPI_REFUSED_LOG_MAX = 8
VALUE_RE = re.compile(r'[A-Za-z0-9_.:/+-]+\Z')
KEY_RE = re.compile(r'[a-z][a-z0-9_.-]{0,31}\Z')  # glue/core/LogLine.hpp
UINT_RE = re.compile(r'[0-9]+\Z')
INT_RE = re.compile(r'-?[0-9]+\Z')
HEX_RE = re.compile(r'0x[0-9a-f]+\Z')
STAGE_MAX = 8  # 7 = sub-stage R (RC6), 8 = sub-stage U (the D2 userspace window)
STAGE_R, STAGE_U = 7, 8
RESULT_COUNTS = (8, 9)  # int32[8] in profiles d0/d1, int32[9] (index 8 = U) in profile d2
CFG_WIDTHS = (1, 2, 4)


class FormatError(ValueError):
    """A string, plist or registry value claims the v1 contract but violates it."""


def _pair_check(key, value):
    if key == 'reg' and not HEX_RE.match(value):
        raise FormatError(f'reg={value} is not lowercase 0x hex')
    if key == 'width' and value not in ('1', '2', '4'):
        raise FormatError(f'width={value} not in 1/2/4')
    if key == 'rw' and value not in ('r', 'w'):
        raise FormatError(f'rw={value} not r/w')
    if key in ('us', 'dropped') and not UINT_RE.match(value):
        raise FormatError(f'{key}={value} is not an unsigned integer')


def parse_log_line(line, strict_events=True):
    """Return the parsed v1 event, None for a line without the v1 prefix, or raise FormatError.

    Text before the prefix (log show/console decoration) is ignored. The result
    has int seq/t_ms/stage/rc, the event name, the free pairs in emitted order
    and the contract text from the prefix on.
    """
    index = line.find(LOG_PREFIX)
    if index < 0:
        return None
    text = line[index:].rstrip('\r\n')
    if len(text.encode('utf-8')) > LOG_MAX_BYTES:
        raise FormatError(f'line is {len(text.encode("utf-8"))} bytes, cap {LOG_MAX_BYTES}')
    body = text[len(LOG_PREFIX):]
    tokens = body.split(' ')
    if '' in tokens:
        raise FormatError('empty token (double or trailing space)')
    pairs = []
    for token in tokens:
        key, sep, value = token.partition('=')
        if not sep or not KEY_RE.match(key):
            raise FormatError(f'token {token!r} is not key=value')
        if not VALUE_RE.match(value):
            raise FormatError(f'value of {key} has characters outside [A-Za-z0-9_.:/+-]')
        pairs.append((key, value))
    keys = [k for k, _ in pairs]
    if tuple(keys[:len(CORE_FIELDS)]) != CORE_FIELDS:
        raise FormatError(f'fields must start {" ".join(CORE_FIELDS)}, got {" ".join(keys[:5])}')
    if len(set(keys)) != len(keys):
        raise FormatError('duplicate key')
    core = dict(pairs[:len(CORE_FIELDS)])
    for key in ('seq', 't_ms'):
        if not UINT_RE.match(core[key]):
            raise FormatError(f'{key}={core[key]} is not an unsigned integer')
    if not UINT_RE.match(core['stage']) or int(core['stage']) > STAGE_MAX:
        raise FormatError(f'stage={core["stage"]} not in 0..{STAGE_MAX}')
    if not INT_RE.match(core['rc']):
        raise FormatError(f'rc={core["rc"]} is not an integer')
    event = core['ev']
    if strict_events and event not in EVENTS:
        raise FormatError(f'unknown event {event}')
    free = dict(pairs[len(CORE_FIELDS):])
    if 'dropped' in free and keys[-1] != 'dropped':
        raise FormatError('dropped=<n> must be the last pair')
    missing = [k for k in EVENT_REQUIRED.get(event, ()) if k not in free]
    if missing:
        raise FormatError(f'ev={event} lacks {" ".join(missing)}')
    for key, value in free.items():
        _pair_check(key, value)
    if event == 'uapi-refused':
        if not HEX_RE.match(free['cmd']) or int(free['cmd'], 16) > 0xffffffff:
            raise FormatError(f'cmd={free["cmd"]} is not a 32-bit lowercase 0x hex command word')
        if not UINT_RE.match(free['n']) or not 1 <= int(free['n']) <= UAPI_REFUSED_LOG_MAX:
            raise FormatError(f'n={free["n"]} not in 1..{UAPI_REFUSED_LOG_MAX}')
    return {'seq': int(core['seq']), 't_ms': int(core['t_ms']), 'stage': int(core['stage']),
            'ev': event, 'rc': int(core['rc']), 'pairs': free, 'text': text}


def check_sequence(events):
    """Sequence problems in one boot's events: seq must rise by exactly 1."""
    problems = []
    for prev, cur in zip(events, events[1:]):
        if cur['seq'] <= prev['seq']:
            problems.append({'kind': 'regress', 'after': prev['seq'], 'seq': cur['seq']})
        elif cur['seq'] != prev['seq'] + 1:
            problems.append({'kind': 'gap', 'after': prev['seq'], 'seq': cur['seq']})
        if cur['t_ms'] < prev['t_ms']:
            problems.append({'kind': 'time-regress', 'after': prev['seq'], 'seq': cur['seq']})
    return problems


SCENARIO_RE = re.compile(r'#\s*scenario=([A-Za-z0-9_.:/+-]+)\s*\Z')


def parse_log_text(text, strict_events=True):
    """Parse every line; returns events, per-line errors, sequence problems and other-version lines.

    Lines starting with `#` are comments. A `# scenario=<name>` comment starts a
    new session (the golden file's convention: seq restarts at 1), so sequences
    are checked per scenario; events and problems carry the scenario name
    (None before the first marker). `scenarios` lists names in order.
    """
    events, errors, other, problems = [], [], [], []
    scenarios, segment, scenario = [], [], None

    def close():
        for problem in check_sequence(segment):
            problems.append(dict(problem, scenario=scenario))

    for number, line in enumerate(text.splitlines(), 1):
        if line.lstrip().startswith('#'):
            match = SCENARIO_RE.match(line.strip())
            if match:
                close()
                segment, scenario = [], match.group(1)
                scenarios.append(scenario)
            continue
        try:
            event = parse_log_line(line, strict_events)
        except FormatError as error:
            errors.append({'line': number, 'error': str(error), 'text': line, 'scenario': scenario})
            continue
        if event is not None:
            event['scenario'] = scenario
            events.append(event)
            segment.append(event)
        elif re.search(r'BigSurfXe: v[0-9]+ ', line):
            other.append({'line': number, 'text': line})
    close()
    return {'events': events, 'errors': errors, 'sequence': problems, 'other_versions': other,
            'scenarios': scenarios}


def parse_log_ndjson(text, strict_events=True):
    """Extract v1 lines from `log show`/`log stream --style ndjson` output and parse them.

    `log stream` first writes a `Filtering the log data using ...` header to stdout; it is not an event.
    A stream holding only that header (no kernel event matched) parses to zero events."""
    messages = []
    for number, line in enumerate(text.splitlines(), 1):
        if not line.strip() or line.startswith('Filtering the log data using '):
            continue
        try:
            record = json.loads(line)
        except json.JSONDecodeError as error:
            raise FormatError(f'ndjson line {number}: {error}') from None
        message = record.get('eventMessage') if isinstance(record, dict) else None
        if isinstance(message, str):
            messages.extend(message.splitlines())
    return parse_log_text('\n'.join(messages), strict_events)


# ---------------------------------------------------------------------------
# Sysctl text and binary results from ServiceSysctl.cpp.

STATE_RE = re.compile(r'(?:(armed-idle|released|released-held|open)'
                      r'|(running|gated):([0-8])'
                      r'|(failed):([0-8]):(-?[0-9]+)'
                      r'|(quarantined|guarded):([0-8]):([0-9]+))\Z')


def parse_state(text):
    """debug.bigsurfxe_state / BigSurfXeState -> {'kind', 'stage', 'rc', 'progress'}."""
    match = STATE_RE.match(text.strip())
    if not match:
        raise FormatError(f'state {text!r} is not a v1 state')
    g = match.groups()
    if g[0]:
        return {'kind': g[0], 'stage': None, 'rc': None, 'progress': None}
    if g[1]:
        return {'kind': g[1], 'stage': int(g[2]), 'rc': None, 'progress': None}
    if g[3]:
        return {'kind': 'failed', 'stage': int(g[4]), 'rc': int(g[5]), 'progress': None}
    return {'kind': g[6], 'stage': int(g[7]), 'rc': None, 'progress': int(g[8])}


def parse_summary(text):
    """debug.bigsurfxe_summary `s1=1 s2=1 s3=-60 ... s6=1 r=0 [u=0]` -> {stage: result}; `r` is stage 7 (R), `u`
    stage 8 (U, profile d2 only)."""
    out = {}
    for token in text.split():
        match = re.match(r'(?:s([1-6])|(r)|(u))=(-?[0-9]+)\Z', token)
        if not match:
            raise FormatError(f'summary token {token!r}')
        stage = STAGE_R if match.group(2) else STAGE_U if match.group(3) else int(match.group(1))
        if stage in out:
            raise FormatError(f'summary repeats {token.split("=")[0]}')
        out[stage] = _result_value(int(match.group(4)), token.split('=')[0])
    return out


def _result_value(value, where):
    if value not in (0, 1) and value >= 0:
        raise FormatError(f'{where}={value}: results are 0, 1 or negative')
    return value


def parse_results(values):
    """BigSurfXeResults (8 numbers, index = stage, 7 = R; 9 in profile d2, 8 = U) -> list of ints."""
    if isinstance(values, (bytes, bytearray)):
        if len(values) not in (4 * n for n in RESULT_COUNTS):
            raise FormatError(f'debug.bigsurfxe_results is {len(values)} bytes, want 32 or 36')
        values = struct.unpack(f'<{len(values) // 4}i', bytes(values))
    values = list(values)
    if len(values) not in RESULT_COUNTS or not all(isinstance(v, int) and not isinstance(v, bool) for v in values):
        raise FormatError('results must be 8 (or, with sub-stage U, 9) integers')
    return [_result_value(v, f'results[{i}]') for i, v in enumerate(values)]


# ---------------------------------------------------------------------------
# IORegistry stage properties

STAGE_DICTS = {1: 'BigSurfXeS1Shim', 2: 'BigSurfXeS2Probe', 3: 'BigSurfXeS3Guc', 4: 'BigSurfXeS4Engines',
               5: 'BigSurfXeS5Store', 6: 'BigSurfXeS6Release', 7: 'BigSurfXeRc6', 8: 'BigSurfXeU'}

# BigSurfXeUapi and debug.bigsurfxe_uapi_stats share the counter layout in glue/core/UapiStats.hpp.
UAPI_COUNTERS_V1 = ('opens-live', 'opens-total', 'opens-refused', 'inflight', 'ioctls', 'ioctl-refused', 'ioctl-etime',
                 'ioctl-restart', 'umaps-live', 'umap-bytes-live', 'umaps-total', 'umap-refused-bar2',
                 'umap-refused-foreign', 'xe-files-live', 'bo-live', 'bo-bytes-live', 'vm-live', 'execq-live',
                 'syncobj-live', 'jobs-submitted', 'jobs-done', 'job-timeouts', 'wedged', 'gt-resets', 'ttm-pages-live',
                 'page-pool-live', 'lkpi-thread-records', 'lkpi-proc-records', 'crit-max-us', 'crit-over-1ms',
                 'irq-leaks')
# v2 appends drm_suballoc entries allocated and not yet freed, and the fences they hold (not *-live counters:
# the suballocator frees its entries only when the ring wraps, so they need not return to the window-open values).
UAPI_SA_COUNTERS = ('suballocs', 'suballoc-fences')
UAPI_COUNTERS_V2 = UAPI_COUNTERS_V1 + UAPI_SA_COUNTERS
# v3 appends reset outcomes; v1/v2 indices remain stable for evidence from installed older kits.
UAPI_RESET_COUNTERS = ('engine-resets', 'engine-reset-failures', 'gt-reset-failures')
UAPI_COUNTERS_V3 = UAPI_COUNTERS_V2 + UAPI_RESET_COUNTERS
# v4 appends syncobj creations and boot-args queries the node answered (cumulative, not *-live).
UAPI_COUNTERS_V4 = UAPI_COUNTERS_V3 + ('syncobjs-created', 'boot-args-queries')
# v5 appends the physically contiguous runs of all live user mappings (umap-runs-live / umaps-live: runs per mapping).
UAPI_COUNTERS = UAPI_COUNTERS_V4 + ('umap-runs-live',)
UAPI_STATS_VERSION = 5
UAPI_LAYOUT_COUNTERS = {1: UAPI_COUNTERS_V1, 2: UAPI_COUNTERS_V2, 3: UAPI_COUNTERS_V3, 4: UAPI_COUNTERS_V4,
                        5: UAPI_COUNTERS}
UAPI_MALLOC_MAX = 16
UAPI_MALLOC_NAME = 24
# version, size, the counters, mallocTypes, reserved, then {char name[24]; uint64 inuse} x 16 (little-endian, x86_64)
UAPI_STATS_LAYOUTS = {v: struct.Struct(f'<II{len(c)}QII') for v, c in UAPI_LAYOUT_COUNTERS.items()}
UAPI_STATS = UAPI_STATS_LAYOUTS[UAPI_STATS_VERSION]
UAPI_MALLOC = struct.Struct(f'<{UAPI_MALLOC_NAME}sQ')
UAPI_STATS_SIZES = {v: st.size + UAPI_MALLOC_MAX * UAPI_MALLOC.size for v, st in UAPI_STATS_LAYOUTS.items()}
UAPI_STATS_SIZE = UAPI_STATS_SIZES[UAPI_STATS_VERSION]   # 840 (v4: 832, v3: 816, v2: 792, v1: 776)
STAGE_COMMON = ('result', 'elapsed-ms', 'progress', 'wdog-s', 'seq-begin', 'seq-end', 'cfg-reads', 'cfg-max-us')
CFG_COUNTERS = ('reads', 'writes', 'cached', 'refused', 'over-1ms', 'max-us')
CFG_SLOW_KEYS = ('reg', 'width', 'rw', 'us', 'stage', 'tag')
CFG_SLOW_MAX = 32
CFG_BUCKETS = 6  # <10us, <100us, <1ms, <10ms, <100ms, >=100ms


def _uint(value, where):
    if not isinstance(value, int) or isinstance(value, bool) or value < 0:
        raise FormatError(f'{where} must be an unsigned integer, got {value!r}')
    return value


def _int(value, where):
    if not isinstance(value, int) or isinstance(value, bool):
        raise FormatError(f'{where} must be an integer, got {value!r}')
    return value


def parse_cfg(cfg):
    """Validate BigSurfXeCfg; returns a normalised dict plus consistency warnings.

    Warnings are invariants the producer should hold (each slow entry is an
    over-1ms access, every >1 ms access falls in a >=1 ms bucket) but that do
    not make the dictionary unreadable.
    """
    if not isinstance(cfg, dict):
        raise FormatError('BigSurfXeCfg must be a dictionary')
    out = {}
    for key in CFG_COUNTERS:
        if key not in cfg:
            raise FormatError(f'BigSurfXeCfg lacks {key}')
        out[key] = _uint(cfg[key], f'BigSurfXeCfg.{key}')
    buckets = cfg.get('buckets')
    if not isinstance(buckets, list) or len(buckets) != CFG_BUCKETS:
        raise FormatError(f'BigSurfXeCfg.buckets must be {CFG_BUCKETS} numbers')
    out['buckets'] = [_uint(v, f'BigSurfXeCfg.buckets[{i}]') for i, v in enumerate(buckets)]
    slow = cfg.get('slow', [])
    if not isinstance(slow, list) or len(slow) > CFG_SLOW_MAX:
        raise FormatError(f'BigSurfXeCfg.slow must be a list of at most {CFG_SLOW_MAX}')
    out['slow'] = []
    for i, entry in enumerate(slow):
        where = f'BigSurfXeCfg.slow[{i}]'
        if not isinstance(entry, dict) or set(entry) != set(CFG_SLOW_KEYS):
            raise FormatError(f'{where} must have exactly {",".join(CFG_SLOW_KEYS)}')
        item = {'reg': _uint(entry['reg'], where + '.reg'), 'us': _uint(entry['us'], where + '.us'),
                'stage': _uint(entry['stage'], where + '.stage'), 'width': entry['width'],
                'rw': entry['rw'], 'tag': entry['tag']}
        if item['width'] not in CFG_WIDTHS or isinstance(item['width'], bool):
            raise FormatError(f'{where}.width not in 1/2/4')
        if item['rw'] not in ('r', 'w'):
            raise FormatError(f'{where}.rw not r/w')
        if item['stage'] > STAGE_MAX:
            raise FormatError(f'{where}.stage > {STAGE_MAX}')
        if not isinstance(item['tag'], str) or not VALUE_RE.match(item['tag']):
            raise FormatError(f'{where}.tag must be a log-safe string')
        out['slow'].append(item)
    warnings = []
    if len(out['slow']) > out['over-1ms']:
        warnings.append('more slow entries than over-1ms accesses')
    if sum(out['buckets'][3:]) < out['over-1ms']:
        warnings.append('over-1ms exceeds the >=1 ms buckets')
    if out['slow'] and out['max-us'] < max(e['us'] for e in out['slow']):
        warnings.append('max-us below a slow entry')
    if any(e['us'] <= 1000 for e in out['slow']):
        warnings.append('slow entry at or below 1 ms')
    out['warnings'] = warnings
    out['slow_flag'] = out['over-1ms'] > 0
    return out


def parse_stage_dict(stage, data):
    """Validate one BigSurfXeS<n>* dictionary's common keys; stage keys are kept as given."""
    where = STAGE_DICTS[stage]
    if not isinstance(data, dict):
        raise FormatError(f'{where} must be a dictionary')
    missing = [k for k in STAGE_COMMON if k not in data]
    if missing:
        raise FormatError(f'{where} lacks {" ".join(missing)}')
    out = dict(data)
    out['result'] = _result_value(_int(data['result'], where + '.result'), where + '.result')
    for key in STAGE_COMMON[1:]:
        out[key] = _uint(data[key], f'{where}.{key}')
    if out['seq-end'] < out['seq-begin']:
        raise FormatError(f'{where}.seq-end before seq-begin')
    if stage == STAGE_U and 'accel' in data:
        # A successful BigSurfXeAccel attachment reports 1 and a failure reports negative errno.
        # Zero means attachment was never attempted, for example after DRM registration failed.
        accel = _int(data['accel'], where + '.accel')
        if accel > 1:
            raise FormatError(f'{where}.accel must be 1, 0 or a negative errno, got {accel}')
        out['accel'] = accel
    return out


# The sandbox route exposes BigSurfXeAccel as an IOService provider. Advertising
# graphics or IOUserClientClass keys could trigger graphics discovery or IOKit's
# default newUserClient handling. Check the provider in the depth-two ioreg dump.
ACCEL_CLASS = 'BigSurfXeAccel'
ACCEL_CLIENT_CLASS = 'IOAccelBigSurfXeDRMClient'
ACCEL_FORBIDDEN_PREFIXES = ('Metal', 'IOGPU', 'IOGL', 'IOAccel', 'IOCFPlugInTypes', 'IOVARendererID', 'GPU',
                            'IOUserClientClass')


def parse_accel(data):
    """`ioreg -a -r -c BigSurfXeAccel -d 2` bytes -> {'present', 'clients': [{creator, pid, name, default-locking}]}.

    The plist form carries no registration state (ioreg -c also lists an attached, unregistered service), so
    whether IOServiceMatching finds it is the harness's IOServiceOpen result, not this view.

    Empty output (no such service) is present False. More than one accelerator, a forbidden property or a child
    of another user-client class is a FormatError."""
    if not data or not data.strip():
        return {'present': False, 'clients': []}
    try:
        root = plistlib.loads(data)
    except Exception as error:
        raise FormatError(f'accelerator ioreg output is not a plist: {error}') from None
    props = select_service(root, ACCEL_CLASS)
    bad = sorted(k for k in props if k.startswith(ACCEL_FORBIDDEN_PREFIXES))
    if bad:
        raise FormatError(f'{ACCEL_CLASS} publishes {" ".join(bad)} (PLAN.md 5.3: no Metal, IOGPU or IOAccel keys)')
    clients = []
    for child in props.get('IORegistryEntryChildren', []) or []:
        if not isinstance(child, dict):
            raise FormatError(f'{ACCEL_CLASS} child is not a dictionary')
        cls = child.get('IOObjectClass')
        if cls != ACCEL_CLIENT_CLASS:
            raise FormatError(f'{ACCEL_CLASS} child of class {cls!r}, want {ACCEL_CLIENT_CLASS}')
        creator = child.get('IOUserClientCreator')
        match = re.fullmatch(r'pid (\d+), (.*)', creator) if isinstance(creator, str) else None
        clients.append({'creator': creator, 'pid': int(match.group(1)) if match else None,
                        'name': match.group(2) if match else None,
                        'default-locking': child.get('IOUserClientDefaultLocking')})
    return {'present': True, 'clients': clients}


def parse_uapi(data):
    """Validate BigSurfXeUapi (registry dictionary) -> {counter: int, 'malloc-inuse': {type: bytes}, 'version'}."""
    if not isinstance(data, dict):
        raise FormatError('BigSurfXeUapi must be a dictionary')
    version = data.get('version')
    if type(version) is not int or version not in UAPI_LAYOUT_COUNTERS:
        raise FormatError(f'BigSurfXeUapi version {version!r}, want one of {sorted(UAPI_LAYOUT_COUNTERS)}')
    counters = UAPI_LAYOUT_COUNTERS[version]
    want = set(counters) | {'version', 'malloc-inuse'}
    if set(data) != want:
        raise FormatError(f'BigSurfXeUapi keys differ: missing {sorted(want - set(data))}, '
                          f'extra {sorted(set(data) - want)}')
    out = {'version': version}
    for key in counters:
        out[key] = _uint(data[key], f'BigSurfXeUapi.{key}')
    malloc = data['malloc-inuse']
    if not isinstance(malloc, dict) or len(malloc) > UAPI_MALLOC_MAX:
        raise FormatError(f'BigSurfXeUapi.malloc-inuse must be a dictionary of at most {UAPI_MALLOC_MAX}')
    out['malloc-inuse'] = {name: _uint(v, f'BigSurfXeUapi.malloc-inuse.{name}') for name, v in malloc.items()}
    return out


def parse_uapi_stats(raw):
    """debug.bigsurfxe_uapi_stats bytes (v5, with v1-v4 accepted from older kits) -> the parse_uapi shape."""
    raw = bytes(raw)
    if len(raw) < 8:
        raise FormatError(f'debug.bigsurfxe_uapi_stats is {len(raw)} bytes')
    version, size = struct.unpack_from('<II', raw)
    if version not in UAPI_LAYOUT_COUNTERS:
        raise FormatError(f'debug.bigsurfxe_uapi_stats version {version}, want one of {sorted(UAPI_LAYOUT_COUNTERS)}')
    counters, layout, want = UAPI_LAYOUT_COUNTERS[version], UAPI_STATS_LAYOUTS[version], UAPI_STATS_SIZES[version]
    if size != want or len(raw) != want:
        raise FormatError(f'debug.bigsurfxe_uapi_stats v{version} size {size} ({len(raw)} bytes), want {want}')
    fields = layout.unpack_from(raw)
    values, count = fields[2:2 + len(counters)], fields[2 + len(counters)]
    if count > UAPI_MALLOC_MAX:
        raise FormatError(f'debug.bigsurfxe_uapi_stats lists {count} malloc types, at most {UAPI_MALLOC_MAX}')
    out = {'version': version, **dict(zip(counters, values)), 'malloc-inuse': {}}
    for i in range(count):
        name, inuse = UAPI_MALLOC.unpack_from(raw, layout.size + i * UAPI_MALLOC.size)
        name = name.split(b'\0', 1)[0].decode('ascii', 'replace')
        if not name:
            raise FormatError(f'debug.bigsurfxe_uapi_stats malloc type {i} has no name')
        out['malloc-inuse'][name] = inuse
    return out


def select_service(entries, cls='BigSurfXe'):
    """Pick the single service of class `cls` from `ioreg -a -r -c <cls> -d 1` output."""
    if isinstance(entries, dict):
        entries = [entries]
    if not isinstance(entries, list):
        raise FormatError('ioreg plist root must be an array or dictionary')
    found = [e for e in entries if isinstance(e, dict)
             and (e.get('IOObjectClass') == cls or e.get('IOClass') == cls)]
    if len(found) != 1:
        raise FormatError(f'expected one {cls} service, found {len(found)}')
    return found[0]


def parse_ioreg(data):
    """`ioreg -a -r -c BigSurfXe -d 1` bytes -> normalised registry view.

    Keys: state, stage, results, stages {n: dict}, cfg (or None), version,
    guard, scanout, irq, raw. Absent optional dictionaries are None.
    """
    try:
        root = plistlib.loads(data)
    except Exception as error:  # plistlib raises several types on bad input
        raise FormatError(f'ioreg output is not a plist: {error}') from None
    props = select_service(root)
    if props.get('IOProviderClass') != 'IOResources':
        raise FormatError(f'IOProviderClass {props.get("IOProviderClass")!r}, want IOResources (PLAN.md D2)')
    for key in ('BigSurfXeState', 'BigSurfXeStage', 'BigSurfXeResults'):
        if key not in props:
            raise FormatError(f'service lacks {key}')
    if not isinstance(props['BigSurfXeState'], str):
        raise FormatError('BigSurfXeState must be a string')
    view = {'state': parse_state(props['BigSurfXeState']),
            'stage': _uint(props['BigSurfXeStage'], 'BigSurfXeStage'),
            'results': parse_results(props['BigSurfXeResults']),
            'stages': {}, 'cfg': None,
            'version': props.get('BigSurfXeVersion'), 'guard': props.get('BigSurfXeGuard'),
            'scanout': props.get('BigSurfXeScanout'), 'irq': props.get('BigSurfXeIrq'), 'raw': props,
            'uapi': parse_uapi(props['BigSurfXeUapi']) if 'BigSurfXeUapi' in props else None}
    if view['stage'] > 6:
        raise FormatError('BigSurfXeStage must be 0..6')
    if STAGE_DICTS[STAGE_U] in props and len(view['results']) <= STAGE_U:
        raise FormatError('BigSurfXeU without a results entry for U (a d2 registry publishes 9 results)')
    for stage, key in STAGE_DICTS.items():
        if key in props:
            view['stages'][stage] = parse_stage_dict(stage, props[key])
    if 'BigSurfXeCfg' in props:
        view['cfg'] = parse_cfg(props['BigSurfXeCfg'])
    return view


# ---------------------------------------------------------------------------

VERDICTS = ('pass', 'fail', 'quarantine', 'guard', 'running', 'not-run', 'inconsistent')


def stage_verdict(stage, state, results, summary=None, stage_dict=None, cfg=None):
    """Verdict for one requested stage (1..6, 7 for R, 8 for U) from parsed state/results.

    Returns {'verdict', 'flags', 'reasons'}. Quarantine and guard win over
    results; any disagreement between state, results, summary and the stage
    dictionary is `inconsistent`. `cfg-slow` is a flag, never a failure.
    """
    if not 1 <= stage <= STAGE_MAX:
        raise ValueError(f'stage {stage} not in 1..{STAGE_MAX}')
    if stage >= len(results):
        return {'verdict': 'not-run', 'flags': [], 'reasons': [f'stage {stage} does not exist in this build']}
    flags, reasons = [], []
    if cfg is not None and cfg.get('over-1ms', 0) > 0:
        flags.append('cfg-slow')
    kind = state['kind']
    if kind == 'quarantined':
        return {'verdict': 'quarantine', 'flags': flags,
                'reasons': [f'quarantined in stage {state["stage"]} at progress {state["progress"]}']}
    if kind == 'guarded':
        return {'verdict': 'guard', 'flags': flags,
                'reasons': [f'NVRAM guard {state["stage"]}:{state["progress"]} present']}
    if kind == 'running':
        return {'verdict': 'running', 'flags': flags, 'reasons': [f'stage {state["stage"]} still running']}
    result = results[stage]
    if summary is not None and stage in summary and summary[stage] != result:
        reasons.append(f'summary s{stage}={summary[stage]} but results[{stage}]={result}')
    if stage_dict is not None and result != 0 and stage_dict['result'] != result:
        reasons.append(f'stage dictionary result {stage_dict["result"]} but results[{stage}]={result}')
    if kind == 'failed':
        if state['stage'] == stage and result != state['rc']:
            reasons.append(f'state rc {state["rc"]} but results[{stage}]={result}')
        if state['stage'] != stage and result < 0:
            reasons.append(f'state names stage {state["stage"]} but stage {stage} failed')
    if kind == 'gated' and state['stage'] == stage and result != 1:
        reasons.append(f'gated at {stage} but results[{stage}]={result}')
    if kind == 'open' and stage == STAGE_U and result != 1:
        reasons.append(f'window open but results[{stage}]={result}')
    if reasons:
        return {'verdict': 'inconsistent', 'flags': flags, 'reasons': reasons}
    if result < 0 or (kind == 'failed' and state['stage'] == stage):
        return {'verdict': 'fail', 'flags': flags, 'reasons': [f'stage {stage} rc {result}']}
    if result == 1:
        return {'verdict': 'pass', 'flags': flags, 'reasons': []}
    return {'verdict': 'not-run', 'flags': flags, 'reasons': [f'stage {stage} not run']}


def registry_verdict(view, stage, summary=None):
    """stage_verdict over a parse_ioreg view."""
    return stage_verdict(stage, view['state'], view['results'], summary,
                         view['stages'].get(stage), view['cfg'])


# ---------------------------------------------------------------------------
# Host orchestration

# Host acceptance maps each check to the step responsible for reporting it.
ACCEPTANCE = (('T-PROV', 'vendor'), ('VENDOR-IDEMPOTENT', 'vendor-populate'), ('T-NOREFS', 'dependencies'), ('T-GPL', 'dependencies'),
              ('T-FORK', 'fork'), ('T-FORK-OBJ', 'audit-evidence'), ('T-CONFIG', 'dependencies'),
              ('T-WARN', 'build'), ('T-KPI', 'audit-candidate'), ('T-ALLOW', 'audit-candidate'),
              ('T-SHADOW', 'audit-candidate'), ('T-PLIST', 'audit-candidate'), ('T-ABI', 'audit-abi'),
              ('T-ABI-COVER', 'audit-abi'), ('T-FW', 'audit-evidence'), ('T-REPRO', 'build'),
              ('T-SELFTEST-BUILD', 'build'), ('HOST-SUITES', 'suites'), ('TOOLS-TESTS', 'tools-tests'))

LIMITATIONS = [
    'Host only: no kext is loaded, signed or installed, and no IOKit, MMIO, DMA, GuC, interrupt or '
    'config-space behaviour is executed.',
    'The lost-wakeup fix needs FreeBSD sleepqueues; it is covered by T-FORK and the D1 stage-1 self-test.',
    'NullMoth bsdcompat C includes XNU headers; host compiles of it run only where a suite provides a host fake.',
    'Build verdicts (T-WARN, T-SELFTEST-BUILD) and the S5 and S7-S9 audit results are taken from build.json as '
    'written by build-xe.py (build 1, which both builds match under T-REPRO); the audits are not run a third time.',
    'Checks reported as skipped (unittest skips, preflight skip records) block acceptance; they are not passes.',
    'Without --with-build every build-dependent check is reported missing and D0 is not accepted.',
    'LeakSanitizer is disabled on macOS; ASan/UBSan/TSan as each suites.json entry requests.',
]

# Child driver: load a tool with runpy and call one function with args/kwargs. Exit 3 = function missing.
DRIVER = r'''
import json, runpy, sys
from pathlib import Path
with open(sys.argv[1]) as stream:
    spec = json.load(stream)
def conv(value):
    if isinstance(value, dict):
        if set(value) == {"$path"}:
            return Path(value["$path"])
        return {k: conv(v) for k, v in value.items()}
    if isinstance(value, list):
        return [conv(v) for v in value]
    return value
ns = runpy.run_path(spec["tool"])
function = ns.get(spec["function"])
if not callable(function):
    sys.exit(3)
kwargs = conv(spec.get("kwargs", {}))
result = function(*[conv(a) for a in spec["args"]], **kwargs)
with open(spec["result"], "w") as stream:
    json.dump(result, stream, indent=2, sort_keys=True, default=str)
'''


def P(path):
    """Mark a JSON argument to be passed to a tool as a pathlib.Path."""
    return {'$path': str(path)}


def sha256(path):
    digest = hashlib.sha256()
    with open(path, 'rb') as stream:
        for block in iter(lambda: stream.read(1 << 20), b''):
            digest.update(block)
    return digest.hexdigest()


def snapshot(root):
    """Hashes of every source this run reads or tests (kext tree, xe tools, their tests and fixtures)."""
    paths = []
    kext = root / KEXT_REL
    if kext.is_dir():
        paths += [p for p in kext.rglob('*') if p.is_file()]
    tools = root / 'tools'
    if tools.is_dir():
        paths += [p for p in tools.glob('*-xe.py') if p.is_file()]
        paths += [p for p in tools.glob('test-gpu-xe.py') if p.is_file()]
        paths += [p for p in (tools / 'tests').glob('test_*xe*.py') if p.is_file()]
        fixtures = tools / 'tests/fixtures/xe'
        if fixtures.is_dir():
            paths += [p for p in fixtures.rglob('*') if p.is_file()]
    return {str(p.relative_to(root)): sha256(p) for p in sorted(set(paths))}


def normalise_checks(value):
    """A §4.2 return value as a list of check dicts, or None if it is not one."""
    if isinstance(value, list) and all(isinstance(c, dict) and 'check' in c and 'pass' in c for c in value):
        return value
    return None


def build_verdicts(build_json):
    """Check dicts from build.json `verdicts` (list of check dicts or {id: bool|dict})."""
    verdicts = build_json.get('verdicts') if isinstance(build_json, dict) else None
    listed = normalise_checks(verdicts)
    if listed is not None:
        return listed
    if isinstance(verdicts, dict):
        out = []
        for check, value in sorted(verdicts.items()):
            ok = value.get('pass') if isinstance(value, dict) else value
            out.append({'check': check, 'pass': ok is True, 'details': value})
        return out
    return []


def checks_status(checks):
    """Step status from its checks: fail if any failed, partial if all passed but some were skipped."""
    if not checks or any(c['pass'] is not True for c in checks):
        return 'fail'
    return 'partial' if any(c.get('skipped') for c in checks) else 'pass'


def unittest_skips(stderr):
    """Number of skipped tests from unittest's summary line (`OK (skipped=2)`), else 0."""
    found = re.findall(r'^(?:OK|FAILED) \(.*?skipped=([0-9]+)', stderr, re.M)
    return int(found[-1]) if found else 0


def acceptance_id(name):
    """The PLAN.md 7.3 id a check name reports: exact, or the longest id followed by '-' (T-PROV-ROWS -> T-PROV)."""
    ids = [c for c, _ in ACCEPTANCE if name == c or name.startswith(c + '-')]
    return max(ids, key=len) if ids else None


def edit_id(check):
    """Fork edit id of a T-FORK result (top level or in details), else the check name."""
    details = check.get('details')
    if isinstance(details, dict) and 'id' in details:
        return details['id']
    return check.get('id', check['check'])


class Host:
    """One `host` run: steps write into numbered subdirectories of `output`."""

    def __init__(self, root, output, args):
        self.root = root
        self.kext = root / KEXT_REL
        self.output = output
        self.args = args
        self.steps = []
        self.tmp = output / 'tmp'
        self.tmp.mkdir()
        env = {k: v for k, v in os.environ.items() if k != 'SDKROOT'}
        env.update(TMPDIR=str(self.tmp), DEVELOPER_DIR=str(args.developer_dir),
                   ASAN_OPTIONS='detect_leaks=0', UBSAN_OPTIONS='halt_on_error=1:print_stacktrace=1',
                   TSAN_OPTIONS='halt_on_error=1')
        self.env = env

    # -- recording ---------------------------------------------------------
    def step_dir(self, name):
        path = self.output / f'{len(self.steps) + 1:02d}-{name}'
        path.mkdir()
        return path

    def record(self, name, title, status, checks=(), details=None, started=None, evidence=None):
        step = {'step': name, 'title': title, 'status': status, 'checks': list(checks),
                'details': details, 'evidence': str(evidence.relative_to(self.output)) if evidence else None,
                'elapsed_s': round(time.monotonic() - started, 3) if started else 0.0}
        self.steps.append(step)
        print(f'[{status:>7}] {name}: {title}', flush=True)
        return step

    def run(self, argv, where, label, timeout, cwd=None, env=None):
        """Run argv with stdout/stderr files under `where`; returns (exit, stdout); exit is None on timeout."""
        started = time.monotonic()
        try:
            result = subprocess.run([str(a) for a in argv], env=dict(self.env, **(env or {})),
                                    cwd=str(cwd or self.root),
                                    capture_output=True, timeout=timeout)
            code, out, err = result.returncode, result.stdout, result.stderr
        except subprocess.TimeoutExpired as error:
            code, out, err = None, error.stdout or b'', (error.stderr or b'') + b'\n[timeout]\n'
        (where / f'{label}.stdout').write_bytes(out)
        (where / f'{label}.stderr').write_bytes(err)
        with open(where / 'commands.jsonl', 'a') as stream:
            stream.write(json.dumps({'label': label, 'argv': [str(a) for a in argv], 'exit': code,
                                     'seconds': round(time.monotonic() - started, 3)}) + '\n')
        return code, out

    def call(self, tool, function, args, where, label, timeout=1800, kwargs=None):
        """Call a §4.2 function in a child python3 -I. Returns ('ok', value) | ('missing', why) | ('error', why)."""
        path = self.root / 'tools' / tool
        if not path.is_file():
            return 'missing', f'tools/{tool} does not exist'
        result = where / f'{label}.json'
        spec = {'tool': str(path), 'function': function, 'args': args, 'kwargs': kwargs or {},
                'result': str(result)}
        spec_file = where / f'{label}.spec.json'
        spec_file.write_text(json.dumps(spec, indent=1, default=str))
        code, _ = self.run([sys.executable, '-I', '-c', DRIVER, spec_file], where, label, timeout)
        if code == 3:
            return 'missing', f'tools/{tool} defines no {function}()'
        if code != 0 or not result.is_file():
            return 'error', f'{tool} {function}() exit {code}; see {label}.stderr'
        return 'ok', json.loads(result.read_text())

    def checked_step(self, name, title, tool, function, args, where, started, timeout=1800, **extra):
        status, value = self.call(tool, function, args, where, function, timeout, **extra)
        if status != 'ok':
            return self.record(name, title, status, details=value, started=started, evidence=where), None
        checks = normalise_checks(value)
        if checks is None:
            return self.record(name, title, 'error', details=f'{function}() did not return check dicts',
                               started=started, evidence=where), value
        return self.record(name, title, checks_status(checks), checks, started=started, evidence=where), value

    # -- steps -------------------------------------------------------------
    def preflight(self):
        started = time.monotonic()
        where = self.step_dir('preflight-inputs')
        status, value = self.call('preflight-xe.py', 'verify_inputs',
                                  [P(self.args.developer_dir), P(self.args.deps), P(self.args.kdk)],
                                  where, 'verify_inputs')
        if status == 'ok':
            self.inputs = value if isinstance(value, dict) else {}
            self.record('preflight-inputs', 'preflight-xe verify_inputs (toolchain, SDKROOT scrub, profile)',
                        'pass' if isinstance(value, dict) else 'error',
                        details={k: value[k] for k in sorted(value) if k != 'env'} if isinstance(value, dict)
                        else value, started=started, evidence=where)
        else:
            self.inputs = None
            self.record('preflight-inputs', 'preflight-xe verify_inputs', status, details=value,
                        started=started, evidence=where)
        started = time.monotonic()
        where = self.step_dir('preflight-firmware')
        lock = self.kext / 'firmware/firmware.lock'
        if (self.root / 'tools/preflight-xe.py').is_file() and not lock.is_file():
            self.record('preflight-firmware', 'preflight-xe check_firmware', 'missing',
                        details=f'{lock.relative_to(self.root)} does not exist', started=started, evidence=where)
            return
        self.checked_step('preflight-firmware', 'preflight-xe check_firmware (lock vs refs/linux-firmware)',
                          'preflight-xe.py', 'check_firmware',
                          [P(lock), P(self.root / 'refs'), P(where / 'firmware')], where, started)

    def vendor(self):
        started = time.monotonic()
        where = self.step_dir('vendor')
        self.checked_step('vendor', 'vendor-xe verify (T-PROV)', 'vendor-xe.py', 'verify', [P(self.root)],
                          where, started)
        self.vendor_populate()

    VENDORED = ('vendor', 'shim', 'provenance.tsv', 'NOTICE', 'LICENSES')

    def vendor_populate(self):
        """VENDOR-IDEMPOTENT: one populate() into a scratch copy of the committed tree must leave it unchanged.

        The scratch root holds copies of refs.lock and the vendored kext parts and a symlink to the read-only
        refs/ (data only; populate writes only under <scratch>/kexts/BigSurfXe). One population, the patch series
        applied once, and one hash pass over the result (AUDIT-OV F-07): vendor/ and shim/ are compared with the
        committed provenance.tsv vendored_sha256 column (T-PROV in the vendor step checks the committed files
        against the same column), provenance.tsv, NOTICE and LICENSES/ with the committed bytes."""
        started = time.monotonic()
        where = self.step_dir('vendor-populate')
        title = 'vendor-xe populate once into a scratch copy; tree must equal the committed one'
        tool = self.root / 'tools/vendor-xe.py'
        absent = [p for p in ('tools/vendor-xe.py', 'refs.lock', 'refs') if not (self.root / p).exists()]
        absent += [str(KEXT_REL / p) for p in self.VENDORED if not (self.kext / p).exists()]
        if absent:
            return self.record('vendor-populate', title, 'missing', details=f'absent: {", ".join(absent)}',
                               started=started, evidence=where)
        scratch = where / 'scratch'
        (scratch / KEXT_REL).mkdir(parents=True)
        (scratch / 'refs').symlink_to(self.root / 'refs')
        shutil.copy2(self.root / 'refs.lock', scratch / 'refs.lock')
        for part in self.VENDORED:
            source = self.kext / part
            if source.is_dir():
                shutil.copytree(source, scratch / KEXT_REL / part, symlinks=True)
            else:
                shutil.copy2(source, scratch / KEXT_REL / part)
        status, value = self.call(tool.name, 'populate', [P(scratch)], where, 'populate-1', 3600)
        if status != 'ok':
            shutil.rmtree(scratch)
            return self.record('vendor-populate', title, status, details=value, started=started, evidence=where)
        checks = [dict(c, round=1) for c in normalise_checks(value) or []]
        lines = (self.kext / 'provenance.tsv').read_text().splitlines()
        rows = [dict(zip(lines[0].split('\t'), line.split('\t'))) for line in lines[1:]] if lines else []
        recorded = {str(KEXT_REL / r['path']): r.get('vendored_sha256') for r in rows if 'path' in r}
        def listing(root):
            return {str(p.relative_to(root)) for part in self.VENDORED
                    for p in ([root / KEXT_REL / part] if (root / KEXT_REL / part).is_file()
                              else (root / KEXT_REL / part).rglob('*')) if p.is_file()}
        committed, populated = listing(self.root), listing(scratch)
        def same(rel):
            if Path(rel).parts[2] in ('vendor', 'shim'):
                return sha256(scratch / rel) == recorded.get(rel)
            return rel in committed and (scratch / rel).read_bytes() == (self.root / rel).read_bytes()
        changed = sorted({rel for rel in populated if not same(rel)} | (committed ^ populated))
        checks.append({'check': 'VENDOR-IDEMPOTENT', 'pass': not changed,
                       'details': {'files': len(committed), 'populations': 1, 'changed': changed[:50],
                                   'changed_count': len(changed),
                                   'compared_with': 'provenance.tsv vendored_sha256 (vendor/, shim/); committed bytes '
                                                    '(provenance.tsv, NOTICE, LICENSES/)'}})
        shutil.rmtree(scratch)
        return self.record('vendor-populate', title, checks_status(checks), checks, started=started,
                           evidence=where)

    def fork(self):
        started = time.monotonic()
        where = self.step_dir('fork')
        edits = self.kext / 'fork_edits.py'
        if not (self.root / 'tools/fork-xe.py').is_file():
            return self.record('fork', 'fork-xe apply/check', 'missing', details='tools/fork-xe.py does not exist',
                               started=started, evidence=where)
        absent = [str(p.relative_to(self.root)) for p in (edits, self.kext / 'vendor', self.kext / 'shim')
                  if not p.exists()]
        if absent:
            return self.record('fork', 'fork-xe apply/check', 'missing',
                               details=f'inputs absent: {", ".join(absent)}', started=started, evidence=where)
        work = where / 'work'
        for part in ('vendor', 'shim'):
            shutil.copytree(self.kext / part, work / part, symlinks=True)
        step, applied = self.checked_step('fork-apply', 'fork-xe apply on a scratch copy of vendor/ and shim/',
                                          'fork-xe.py', 'apply', [P(edits), P(work)], where, started)
        started = time.monotonic()
        if step['status'] != 'pass':
            return self.record('fork', 'fork-xe check (T-FORK presence)', 'skipped',
                               details='apply did not pass', started=started, evidence=where)
        step, _ = self.checked_step('fork', 'fork-xe check (T-FORK presence report)', 'fork-xe.py', 'check',
                                    [P(edits), P(work)], where, started)
        step['details'] = {'ids': sorted({str(edit_id(c)) for c in step['checks']}),
                           'applied': len(applied) if isinstance(applied, list) else None}
        shutil.rmtree(work)
        return step

    def build(self):
        started = time.monotonic()
        where = self.step_dir('build')
        tool = self.root / 'tools/build-xe.py'
        if not tool.is_file():
            self.builds = []
            return self.record('build', 'build-xe twice (T-REPRO) and build.json verdicts', 'missing',
                               details='tools/build-xe.py does not exist', started=started, evidence=where)
        if not self.args.with_build:
            self.builds = []
            return self.record('build', 'build-xe twice', 'skipped', details='--with-build not given',
                               started=started, evidence=where)
        self.builds = []
        checks = []
        for n in (1, 2):
            out = where / f'build-{n}'
            code, _ = self.run([sys.executable, '-I', tool, '--developer-dir', self.args.developer_dir,
                                '--deps', self.args.deps, '--kdk', self.args.kdk, '--output', out],
                               where, f'build-{n}', self.args.build_timeout)
            info = None
            if code == 0 and (out / 'build.json').is_file():
                info = json.loads((out / 'build.json').read_text())
            self.builds.append({'output': out, 'exit': code, 'json': info})
            checks.append({'check': f'BUILD-{n}', 'pass': info is not None,
                           'details': {'exit': code, 'build_json': info is not None}})
        if all(b['json'] is not None for b in self.builds):
            checks += [dict(c, build=1) for c in build_verdicts(self.builds[0]['json'])]
            checks += [dict(c, build=2) for c in build_verdicts(self.builds[1]['json'])]
            checks.append(self.repro())
        ok = all(c['pass'] is True for c in checks)
        return self.record('build', 'build-xe twice into fresh directories; build.json verdicts and T-REPRO',
                           'pass' if ok else 'fail', checks, started=started, evidence=where)

    def repro(self):
        digests, binaries = [], []
        for b in self.builds:
            info = b['json']
            digests.append(info.get('input_digest', info.get('build_id')))
            binary = b['output'] / 'BigSurfXe.kext/Contents/MacOS/BigSurfXe'
            binaries.append(sha256(binary) if binary.is_file() else None)
        ok = (None not in digests and digests[0] == digests[1] and None not in binaries
              and binaries[0] == binaries[1])
        return {'check': 'T-REPRO', 'pass': ok, 'details': {'input_digest': digests, 'binary_sha256': binaries}}

    def audits(self):
        """The S5 and S7-S9 audits of build 1, reported from its build.json (AUDIT-OV F-08). build-xe.py ran them
        on its own outputs in both builds (tools/build-xe.py s5_dependencies, s7_s9_audits) and tags each result
        with the producing function; running them a third time here, with the same arguments on the same files,
        added nothing. What they read of the final candidate is build 1's bundle, so AUDITED-BINARY checks that the
        shipped executable is the one build-xe audited (its T-BUNDLE binary_sha256)."""
        built = bool(self.builds) and all(b['json'] is not None for b in self.builds)
        specs = (('dependencies', 'preflight-xe audit_dependencies (T-NOREFS, T-GPL, T-CONFIG)',
                  'preflight-xe.py', 'audit_dependencies'),
                 ('audit-candidate', 'audit-xe audit_candidate (T-KPI, T-ALLOW, T-SHADOW, T-PLIST, T-CLOSURE)',
                  'audit-xe.py', 'audit_candidate'),
                 ('audit-abi', 'audit-xe audit_abi (T-ABI, T-ABI-COVER, UUID)', 'audit-xe.py', 'audit_abi'),
                 ('audit-evidence', 'audit-xe audit_evidence (T-FORK-OBJ, T-FW)', 'audit-xe.py', 'audit_evidence'))
        bound = self.audited_binary() if built else None
        for name, title, tool, function in specs:
            started = time.monotonic()
            where = self.step_dir(name)
            if not (self.root / 'tools' / tool).is_file():
                self.record(name, title, 'missing', details=f'tools/{tool} does not exist', started=started,
                            evidence=where)
                continue
            if not built:
                self.record(name, title, 'skipped', details='needs a successful --with-build', started=started,
                            evidence=where)
                continue
            checks = [dict(c) for c in build_verdicts(self.builds[0]['json']) if c.get('audit') == function]
            (where / f'{function}.json').write_text(json.dumps(checks, indent=2, sort_keys=True, default=str))
            if not checks:
                self.record(name, title, 'missing', details=f'build-1/build.json records no {function} results',
                            started=started, evidence=where)
                continue
            if function in ('audit_candidate', 'audit_evidence'):
                checks.append(bound)
            self.record(name, title, checks_status(checks), checks, started=started, evidence=where,
                        details={'source': 'build-1/build.json verdicts', 'audit': function})

    def audited_binary(self):
        """AUDITED-BINARY: build 1's executable hashes to the T-BUNDLE binary_sha256 its audits read."""
        info = self.builds[0]['json']
        binary = Path((info.get('artifacts') or {}).get('bundle') or self.builds[0]['output'] / 'BigSurfXe.kext')
        binary = binary / 'Contents/MacOS/BigSurfXe'
        recorded = next((v['details'].get('binary_sha256') for v in build_verdicts(info)
                         if v['check'] == 'T-BUNDLE' and isinstance(v.get('details'), dict)), None)
        actual = sha256(binary) if binary.is_file() else None
        return {'check': 'AUDITED-BINARY', 'pass': actual is not None and actual == recorded,
                'details': {'binary': str(binary), 'sha256': actual, 'build_json_t_bundle': recorded}}

    def suites(self):
        started = time.monotonic()
        where = self.step_dir('suites')
        files = sorted((self.kext / 'tests').glob('*/suites.json')) if (self.kext / 'tests').is_dir() else []
        if not files:
            return self.record('suites', 'kexts/BigSurfXe/tests/*/suites.json host suites', 'missing',
                               details='no suites.json found', started=started, evidence=where)
        checks = []
        for suites_json in files:
            group = suites_json.parent.name
            try:
                suites = json.loads(suites_json.read_text())
                if not isinstance(suites, list):
                    raise ValueError('root is not a list')
            except ValueError as error:
                checks.append({'check': f'HOST-SUITE:{group}', 'pass': False, 'details': f'bad suites.json: {error}'})
                continue
            for suite in suites:
                checks.append(self.suite(group, suites_json.parent, suite, where))
        return self.record('suites', f'{len(checks)} host suites from {len(files)} suites.json',
                           checks_status(checks), checks, started=started, evidence=where)

    def selftest_host(self):
        """tests/selftest/run_host.py: the fork-applied lost-wakeup/RCU variants and controls (X11)."""
        started = time.monotonic()
        where = self.step_dir('selftest-host')
        title = 'kexts/BigSurfXe/tests/selftest/run_host.py (forked + control variants)'
        runner = self.kext / 'tests/selftest/run_host.py'
        if not runner.is_file():
            return self.record('selftest-host', title, 'missing', details='run_host.py does not exist',
                               started=started, evidence=where)
        out = where / 'out'
        code, _ = self.run([sys.executable, '-I', runner, '--output', out], where, 'run_host', self.args.suite_timeout)
        details = {'exit': code}
        report = out / 'report.json'
        if report.is_file():
            try:
                data = json.loads(report.read_text())
                details['report_pass'] = data.get('pass', data.get('passed'))
            except ValueError:
                details['report_pass'] = None
        check = {'check': 'HOST-SUITE:selftest/run_host', 'pass': code == 0, 'details': details}
        return self.record('selftest-host', title, checks_status([check]), [check], started=started, evidence=where)

    def resolve_source(self, source, suite_dir):
        for base in (self.kext, suite_dir):
            path = (base / source).resolve()
            if path.is_file():
                return path
        return None

    def suite(self, group, suite_dir, suite, where):
        name = suite.get('name') if isinstance(suite, dict) else None
        check = f'HOST-SUITE:{group}/{name}'
        if (not isinstance(name, str) or not isinstance(suite.get('sources'), list) or not suite['sources']
                or not isinstance(suite.get('flags', []), list)
                or suite.get('sanitize', 'address,undefined') not in ('address,undefined', 'thread')):
            return {'check': check, 'pass': False, 'details': 'entry does not match {name, sources, flags, sanitize}'}
        label = re.sub(r'[^A-Za-z0-9_.-]', '_', f'{group}-{name}')
        sources = []
        refs = (self.root / 'refs').resolve()
        for source in suite['sources']:
            path = self.resolve_source(str(source), suite_dir)
            if path is None:
                return {'check': check, 'pass': False, 'details': f'source not found: {source}'}
            if refs in path.parents:
                return {'check': check, 'pass': False, 'details': f'refuses to compile from refs/: {source}'}
            sources.append(path)
        flags = [str(f) for f in suite.get('flags', [])]
        sanitize = ['-fsanitize=' + suite.get('sanitize', 'address,undefined'), '-fno-sanitize-recover=all']
        base = ['-Wall', '-Wextra', '-Werror', '-g'] + sanitize
        binary = where / label
        objects = []
        for i, source in enumerate(sources):
            if source.suffix == '.c':
                compiler, std = 'clang', [] if any(f.startswith('-std=') for f in flags) else ['-std=gnu11']
            else:
                compiler, std = 'clang++', [] if any(f.startswith('-std=') for f in flags) else ['-std=c++17']
            obj = where / f'{label}.{i}.o'
            code, _ = self.run(['xcrun', compiler] + std + base + flags + ['-c', source, '-o', obj],
                               where, f'{label}.cc{i}', 600)
            if code != 0:
                return {'check': check, 'pass': False, 'details': f'compile of {source.name} exit {code}'}
            objects.append(obj)
        code, _ = self.run(['xcrun', 'clang++'] + sanitize + objects + ['-o', binary], where, f'{label}.link', 600)
        if code != 0:
            return {'check': check, 'pass': False, 'details': f'link exit {code}'}
        code, out = self.run([binary], where, f'{label}.run', self.args.suite_timeout,
                             env={'BSXE_TESTS_DIR': str(self.kext / 'tests')})
        details = {'exit': code, 'sources': [str(s.relative_to(self.root)) for s in sources]}
        ok = code == 0
        try:
            counts = json.loads(out)
        except ValueError:
            counts = None
        if isinstance(counts, dict) and 'FAIL' in counts:
            details['counts'] = counts
            ok = ok and counts.get('FAIL') == 0
        return {'check': check, 'pass': ok, 'details': details}

    def tools_tests(self):
        started = time.monotonic()
        where = self.step_dir('tools-tests')
        tests = sorted((self.root / 'tools/tests').glob('test_*xe*.py'))
        if not tests:
            return self.record('tools-tests', 'tools/tests/test_*xe*.py', 'missing', details='none found',
                               started=started, evidence=where)
        checks = []
        for test in tests:
            code, _ = self.run([sys.executable, '-I', test], where, test.stem, self.args.suite_timeout)
            skipped = unittest_skips((where / f'{test.stem}.stderr').read_text(errors='replace'))
            check = {'check': f'TOOLS-TEST:{test.name}', 'pass': code == 0, 'details': {'exit': code}}
            if skipped:
                check.update(skipped=True, details={'exit': code, 'skipped_tests': skipped})
            checks.append(check)
        return self.record('tools-tests', f'{len(checks)} tools/tests/test_*xe*.py under python3 -I',
                           checks_status(checks), checks, started=started, evidence=where)

    # -- verdict -----------------------------------------------------------
    def acceptance(self):
        by_step = {s['step']: s for s in self.steps}
        table = []
        for check, producer in ACCEPTANCE:
            if check == 'HOST-SUITES':
                found = by_step['suites']['checks'] + by_step.get('selftest-host', {}).get('checks', [])
            elif check == 'TOOLS-TESTS':
                found = by_step['tools-tests']['checks']
            else:
                found = [c for s in self.steps for c in s['checks'] if acceptance_id(c['check']) == check]
            own = by_step[producer]['checks'] if producer in by_step else []
            from_producer = [c for c in own if c in found]
            if check == 'HOST-SUITES' and not by_step.get('selftest-host', {}).get('checks'):
                from_producer = []  # both the suites.json suites and run_host.py must have run
                producer = 'selftest-host' if by_step['suites']['checks'] else producer
            if found and not all(c['pass'] is True for c in found):
                status, reason = 'fail', f'{sum(c["pass"] is not True for c in found)} of {len(found)} result(s) failed'
            elif from_producer and any(c.get('skipped') for c in found):
                status = 'skipped'
                reason = f'{sum(bool(c.get("skipped")) for c in found)} of {len(found)} result(s) skipped'
            elif from_producer:
                status, reason = 'pass', f'{len(found)} result(s)'
            else:
                # Results from other steps alone (e.g. preflight T-FW before the build audit) do not accept.
                step = by_step.get(producer)
                status = 'missing'
                reason = (f'step {producer} {step["status"]}: {step["details"]}' if step and step['status'] != 'pass'
                          else f'step {producer} reported no {check}')
                if found:
                    reason += f' ({len(found)} partial result(s) from other steps passed)'
            table.append({'check': check, 'status': status, 'step': producer, 'reason': reason})
        return table


def host(root, args):
    """Run every D0 step; returns (exit code, summary dict). `root` is the repository root."""
    if args.output.exists():
        raise SystemExit(f'output must not exist: {args.output}')
    output = args.output.resolve()
    output.mkdir(parents=True)
    run = Host(root, output, args)
    before = snapshot(root)
    run.preflight()
    run.vendor()
    run.fork()
    run.build()
    run.audits()
    run.suites()
    run.selftest_host()
    run.tools_tests()
    after = snapshot(root)
    changed = sorted(k for k in set(before) | set(after) if before.get(k) != after.get(k))
    table = run.acceptance()
    counts = {}
    for step in run.steps:
        counts[step['status']] = counts.get(step['status'], 0) + 1
    clean = not any(s['status'] in ('fail', 'error') for s in run.steps) and not changed
    # D0 is accepted only by a clean run: every check passed (none skipped or missing), no step failed or
    # errored, and no source changed while the run read it.
    accepted = clean and all(row['status'] == 'pass' for row in table)
    passed = clean and (accepted or not args.with_build)
    summary = {'passed': passed, 'd0_accepted': accepted, 'with_build': bool(args.with_build),
               'hardware_qualified': False, 'step_counts': counts,
               'steps': [{k: s[k] for k in ('step', 'status', 'title', 'evidence')} for s in run.steps],
               'acceptance': table, 'sources_changed_during_run': changed}
    report = dict(summary, root=str(root), output=str(output), argv=sys.argv,
                  inputs={'developer_dir': str(args.developer_dir), 'deps': str(args.deps), 'kdk': str(args.kdk)},
                  python=sys.version, source_hashes=before, step_results=run.steps, limitations=LIMITATIONS)
    (output / 'report.json').write_text(json.dumps(report, indent=2, default=str) + '\n')
    (output / 'summary.json').write_text(json.dumps(summary, indent=2, default=str) + '\n')
    lines = [f'BigSurfXe host run {output}', f'passed={passed} d0_accepted={accepted} '
             f'with_build={bool(args.with_build)} hardware_qualified=false', '', 'Steps:']
    lines += [f'  {s["status"]:8} {s["step"]:18} {s["title"]}' for s in run.steps]
    lines += ['', 'D0 acceptance (PLAN.md 7.3):']
    lines += [f'  {r["status"]:8} {r["check"]:17} {r["reason"]}' for r in table]
    if changed:
        lines += ['', 'Sources changed during the run:'] + [f'  {c}' for c in changed]
    (output / 'summary.txt').write_text('\n'.join(lines) + '\n')
    print('\n'.join(lines))
    return (0 if passed else 1), summary


# ---------------------------------------------------------------------------
# Remote stage runs

# LogLine.cpp recognizes gfx0-busy directly. event_kind also accepts the
# unknown-event encoding ev=step bad-ev=gfx0-busy from ServiceLog.cpp.
PROVISIONAL_EVENTS = frozenset(('gfx0-busy',))
REMOTE_STAGES = {'1': 1, '2': 2, '3': 3, '4': 4, '5': 5, '6': 6, 'rc6': 7, 'abort': 99, 'collect': 0}
# Match glue/core/Watchdog.cpp kDefaults. Abort uses the release stage's timeout.
STAGE_WDOG_S = {1: 120, 2: 30, 3: 90, 4: 60, 5: 60, 6: 60, 7: 150, 8: 30}   # 8 = U, per open and close item
POLL_S = 2
POLL_GRACE_S = 30            # Extra time for the host to observe a settled state after the watchdog deadline.
UPTIME_MIN_S = 180
# Allow ordinary software compositing. The precheck uses the higher of the
# mean CPU sample and the rate calculated from WindowServer's CPU time.
WINDOWSERVER_CPU_LIMIT = 90.0
_probes = runpy.run_path(str(ROOT / 'tools/display-probes-xe.py'), init_globals={'FormatError': FormatError})
CPU_SAMPLES = _probes['CPU_SAMPLES']
parse_ioreg_entries = _probes['parse_ioreg_entries']
parse_ps_time = _probes['parse_ps_time']
parse_windowserver_cpu = _probes['parse_windowserver_cpu']
LEASE_PATH = '/Users/Shared/bigsurf-lease.json'  # tools/surface.py LEASE
# Avoid concurrent reads of 00:02.0 configuration space and forced IOKit rematching (#36).
CONFIG_READERS = ('kmutil', 'kextload', 'kextunload', 'kextutil', 'kextcache', 'system_profiler',
                  'SystemInformation', 'System Information', 'ioreg', 'displayplacer', 'SwitchResX Daemon')
LOG_PREDICATE = 'process == "kernel" AND eventMessage CONTAINS "BigSurfXe: v1 "'
WAIT_UPTIME_POLL_S = 10      # remote --wait-uptime
WAIT_UPTIME_CAP_S = 600
RANGE_PAUSE_S = 10           # remote --stage A-B: pause between stages
RANGE_LAST = 5               # 6, rc6 and abort never run from a range
PANIC_DIR = '/Library/Logs/DiagnosticReports'
PANIC_NAME_RE = re.compile(r'(?:Retired/)?[A-Za-z0-9_.-]+\.panic\Z')
PANIC_WINDOW_S = 48 * 3600   # collect: reports this young that --since does not hold (future mtimes pass: fast boot clock)
PANIC_KEXT = 'org.bigsurf.BigSurfXe'
PRECHECK_NAME_RE = re.compile(r'RUN-[A-Z0-9-]+\Z')
# The v1 event stream omits xe printk diagnostics. Reading dmesg requires root,
# and the bigsurf-esp helper has no dmesg verb.
DMESG_COMMAND = "sudo -S -p '' /sbin/dmesg"
DMESG_COMMAND_NOPASS = 'sudo -n /sbin/dmesg'
XE_DMESG_RE = re.compile(r'xe 0000|\[drm\]|BigSurfXe|NullMoth|GuC|Timedout|reset')
XE_DMESG_SUMMARY_MAX = 300   # summary.txt lines; dmesg.txt keeps everything
# Read the kext's ring for xe job timeouts, resets and wedges. The system message
# buffer is shared with other drivers and can wrap before collection. E-LKPI-KMSG-DEV
# and E-LKPI-KMSG-PR copy notice and higher levels with glue/core/LogLine.hpp kKmsgPrefix.
KMSG_PREFIX = 'BigSurfXe: kmsg '

QUERIES = {
    'lease': f'cat {LEASE_PATH} 2>/dev/null || true',
    'clock': 'sysctl -n kern.boottime; date +%s',
    'pmset': 'pmset -g',
    'display-assertion': "pmset -g assertions | grep -c 'PreventUserIdleDisplaySleep[[:space:]]*1' || true",
    'processes': 'ps -axo comm=',
    'gpuwrangler': 'ioreg -a -r -c AppleGPUWrangler -d 1',
    'service': 'ioreg -a -r -c BigSurfXe -d 1',
    'display-early': 'ioreg -a -r -c BigSurfDisplayEarly -d 1',   # --ram-scanout only (#102)
    'bigsurf-framebuffer': 'ioreg -a -r -c IOFramebuffer -d 1',
    'iondrv': 'ioreg -a -r -c IONDRVFramebuffer -d 1',
    'windowserver-pid': 'pgrep -x WindowServer || true',
    'windowserver-cpu': _probes['WINDOWSERVER_CPU_COMMAND'],
    'log-show': '/usr/bin/log show --last boot --style ndjson --predicate ' + "'" + LOG_PREDICATE + "'",
    'echo': 'echo bigsurfxe-alive',
    'panics': 'ls -1t /Library/Logs/DiagnosticReports 2>/dev/null | grep -i -E "panic|kernel" | head -20 || true',
    # collect: the Surface clock, then "<mtime> <name>" per kernel panic report
    'panic-list': (f'cd {PANIC_DIR} 2>/dev/null || exit 0; date +%s; '
                   'find . -maxdepth 2 -name "*.panic" -exec stat -f "%m %N" {} + 2>/dev/null | sed "s|^\\([0-9]*\\) [.]/|\\1 |"; true'),
    # --wait-uptime: the difference is computed on the Surface, one integer
    'uptime': "echo $(( $(date +%s) - $(sysctl -n kern.boottime | sed -E 's/^[{] sec = ([0-9]+),.*/\\1/') ))",
    # Query registry properties without opening the sandbox provider or its device nodes.
    'accel': f'ioreg -a -r -c {ACCEL_CLASS} -d 2',
    'metal-accel': 'ioreg -a -r -c BigSurfAccel -d 4',
    'dri-nodes': 'ls -1 /dev/dri 2>/dev/null || true',
}

REMOTE_LIMITATIONS = [
    'One remote run is evidence for one stage on one boot; #97 acceptance needs every stage over several cold '
    'boots plus the owner\'s batched visual check after stage 6 (glue-plan.md 9.4).',
    'PLAN.md 6.2 item 1 "no app launched for the session" and "the owner does not touch the device" are not '
    'measurable from ssh; they are the coordinator\'s responsibility.',
    'The prechecks read registry properties only (ioreg -r -c <class> -d 1); none of them dumps GFX0 or its '
    'configuration space.',
    'Scanout integrity is the kext\'s own register/PTE/frame-counter check; pixels need the owner\'s eyes '
    '(glue-plan.md 2.6).',
]


def event_kind(event):
    """The event a v1 line reports: `ev`, or the provisional name carried by `ev=step bad-ev=<name>`."""
    if event['ev'] == 'step' and event['pairs'].get('bad-ev') in PROVISIONAL_EVENTS:
        return event['pairs']['bad-ev']
    return event['ev']


def find_key(value, key):
    """First value stored under `key` anywhere in a plist tree, else None."""
    if isinstance(value, dict):
        if key in value:
            return value[key]
        children = value.values()
    elif isinstance(value, list):
        children = value
    else:
        return None
    for child in children:
        found = find_key(child, key)
        if found is not None:
            return found
    return None


def tgp_value(debug_gpus):
    """GPUWrangler's discovery-pass timestamp `tgp` from its `debug-gpus` property (#36), else None."""
    if isinstance(debug_gpus, (list, tuple)):
        # the live property is an array with one dict per GPU (ioreg -a on 25G241)
        for entry in debug_gpus:
            value = tgp_value(entry)
            if value is not None:
                return value
        return None
    if isinstance(debug_gpus, dict):
        return debug_gpus.get('tgp')
    if isinstance(debug_gpus, (bytes, bytearray)):
        debug_gpus = bytes(debug_gpus).decode('latin-1')
    if isinstance(debug_gpus, str):
        match = re.search(r'tgp\W{0,3}([0-9]+)', debug_gpus)
        if match:
            return int(match.group(1))
        return 'present' if 'tgp' in debug_gpus else None
    return None


def parse_pmset(text):
    out = {}
    for key in ('displaysleep', 'sleep'):
        match = re.search(rf'^\s*{key}\s+([0-9]+)', text, re.M)
        out[key] = int(match.group(1)) if match else None
    return out


def parse_uptime(text):
    lines = text.splitlines()
    match = re.search(r'sec = ([0-9]+)', lines[0]) if lines else None
    if not match or len(lines) < 2 or not UINT_RE.match(lines[1].strip()):
        raise FormatError(f'kern.boottime/date output {text!r}')
    boot, now = int(match.group(1)), int(lines[1].strip())
    return {'boottime': boot, 'now': now, 'uptime_s': now - boot}


def unforceable(check):
    """RUN-LEASE, the boot-args rows and RUN-RAM-SCANOUT (#102): --force-precheck never overrides them."""
    return check in ('RUN-LEASE', 'RUN-RAM-SCANOUT') or check.startswith('RUN-BOOTARGS-')


# #102: DisplayEarly's registry facts (drivers/Display/EarlyService.cpp publish/publishContract), read by
# RUN-RAM-SCANOUT as BigSurfXe stage 2a reads them (glue/xnu/probe/ProbeXnu.cpp ramScanout).
EARLY_CLASS = 'BigSurfDisplayEarly'
RAM_FACTS = {'state': 'BigSurfRamScanout', 'step': 'BigSurfRamScanoutStep', 'result': 'BigSurfRamScanoutResult',
             'open': 'BigSurfRamScanoutProviderOpen', 'contract': 'BigSurfRamScanoutContract',
             'idle': 'BigSurfRamScanoutPowerIdle', 'pat-index': 'BigSurfRamScanoutPatIndex',
             'gpu': 'BigSurfRamScanoutGpu', 'bytes': 'BigSurfRamScanoutBytes',
             'physical': 'BigSurfRamScanoutPhysical', 'window-base': 'BigSurfRamScanoutWindowBase',
             'window-bytes': 'BigSurfRamScanoutWindowBytes', 'inherited': 'BigSurfRamScanoutInheritedSurface'}
RAM_BOOT_ARGS = ('bigsurf-ram=3', 'bigsurf-ram-xe=1')
# With the RAM scanout contract bigsurf-ram-xe=1 (#102), bigsurf-display=2 allows
# BigSurfFramebuffer to adopt DisplayEarly's RAM block (#44). It holds no GFX0 open,
# MMIO or lease (bsxe::framebufferOwnsGfx0), so the ownership and liveness
# checks accept that framebuffer in place of IONDRVFramebuffer.
FB_ADOPT_ARG = 'bigsurf-display=2'
FB_ADOPTED = 'adopted-early-ram'   # BigSurfDisplayCapability of the adopting framebuffer


def fb_adopt_boot(tokens, ram):
    """True when a --ram-scanout boot carries bigsurf-display=2 together with bigsurf-ram-xe=1 (#44 H3)."""
    return bool(ram) and FB_ADOPT_ARG in tokens and 'bigsurf-ram-xe=1' in tokens


def adopted_framebuffers(entries):
    """(adopted count, other count) of BigSurfFramebuffer registry entries."""
    ours = [e for e in entries if e.get('IOObjectClass') in ('BigSurfIntelFramebuffer', 'BigSurfFramebuffer')]
    adopted = sum(1 for e in ours if e.get('BigSurfDisplayCapability') == FB_ADOPTED)
    return adopted, len(ours) - adopted
GGTT_WINDOW_ARGS = ('bigsurf-ggtt-start', 'bigsurf-ggtt-bytes')
RAM_PAT_STAGES = (3, 4, 5, STAGE_R)   # pat-gt-/pat-media-mismatches 0 (G3 and the #102 PAT hold); U on close


def boot_window(tokens):
    """(start, bytes) of the boot-arg GGTT window; None where absent or not a number."""
    values = {}
    for token in tokens:
        name, _, value = token.partition('=')
        if name in GGTT_WINDOW_ARGS:
            try:
                values[name] = int(value, 0)
            except ValueError:
                values[name] = None
    return tuple(values.get(name) for name in GGTT_WINDOW_ARGS)


def ram_facts(entries, tokens):
    """(ok, facts, problems): the one BigSurfDisplayEarly's #102 facts against the C-1/C-3/C-4 contract."""
    ours = [e for e in entries if e.get('IOObjectClass') == EARLY_CLASS or e.get('IOClass') == EARLY_CLASS]
    if len(ours) != 1:
        return False, None, [f'{len(ours)} {EARLY_CLASS} services (want exactly 1)']
    e = ours[0]

    def num(key):
        value = e.get(RAM_FACTS[key])
        return value if isinstance(value, int) and not isinstance(value, bool) else None
    facts = {k: e.get(v) if k in ('state', 'step', 'open', 'idle') else num(k) for k, v in RAM_FACTS.items()}
    problems = []
    for key, want in (('state', 'redirected'), ('step', 'done'), ('result', 0), ('open', 'yielded'),
                      ('contract', 1), ('idle', True)):
        if facts[key] != want:
            problems.append(f'{RAM_FACTS[key]} {facts[key]!r} (want {want!r})')
    if facts['pat-index'] is None:
        problems.append(f'{RAM_FACTS["pat-index"]} not published')
    base, size, gpu, ram = (facts[k] for k in ('window-base', 'window-bytes', 'gpu', 'bytes'))
    want = boot_window(tokens)
    if None in want or (base, size) != want:
        problems.append(f'window {base!r}+{size!r}, boot-arg window {want}')
    if None in (base, size, gpu, ram) or not ram or gpu < base or gpu + ram > base + size:
        problems.append(f'RAM block {gpu!r}+{ram!r} not inside the window')
    return not problems, facts, problems


def ram_stage_row(view, target, facts, events, close=False):
    """RAM-SCANOUT-STAGE (#102): gt-resets 0 and the requested stage's RAM-scanout / PAT-hold keys."""
    if view is None:
        return 'fail', 'no BigSurfXe service after the stage'
    problems = []
    uapi = view.get('uapi')
    if uapi is None:
        problems.append('no BigSurfXeUapi (a d2 kit counts gt-resets)')
    elif uapi.get('gt-resets') != 0:
        problems.append(f'gt-resets {uapi.get("gt-resets")} (must stay 0)')
    d = view['stages'].get(target)
    checked = ['gt-resets']
    if target != 1:
        if d is None:
            problems.append(f'no {STAGE_DICTS[target]} dictionary')
            d = {}
        want = {}
        if target == 2:
            want = {'ram-scanout': 'redirected', 'scan-full': 1, 'pat-xe-match': 1, 'tlbto-guard': 'ram'}
            if facts:
                want.update({'ram-gpu': facts['gpu'], 'ram-bytes': facts['bytes'], 'ram-pat-index': facts['pat-index']})
            scans = [e['pairs'] for e in events if e['pairs'].get('what') == 'ggtt-scan']
            if scans and scans[-1].get('requested-full') != '0':
                problems.append(f'ggtt-scan requested-full={scans[-1].get("requested-full")} (want 0: the RAM '
                                'facts force the full scan)')
        if target in RAM_PAT_STAGES or (target == STAGE_U and close):
            want.update({'pat-gt-mismatches': 0, 'pat-media-mismatches': 0})
        if target == 6:
            want['pat-hold'] = 'ok'
        want['scanout'] = 'ok'
        for key, value in want.items():
            if d.get(key) != value:
                problems.append(f'{key}={d.get(key)!r} (want {value!r})')
        checked += list(want)
    return ('fail' if problems else 'pass'), '; '.join(problems) or f'{" ".join(checked)} as the #102 contract wants'


def precheck_name(text):
    """argparse type of --force-precheck: one RUN-* name that may be forced."""
    if not PRECHECK_NAME_RE.match(text):
        raise argparse.ArgumentTypeError(f'{text!r} is not a precheck name (RUN-...)')
    if unforceable(text):
        raise argparse.ArgumentTypeError(f'{text} can never be forced')
    return text


def stage_range(text):
    """`A-B` (1 <= A <= B <= 5) -> ['A', ..., 'B']; ValueError otherwise (6, rc6 and abort never run in a range)."""
    match = re.fullmatch(r'([0-9]+)-([0-9]+)', text or '')
    if not match:
        raise ValueError(f'unknown stage {text!r}')
    first, last = int(match.group(1)), int(match.group(2))
    if not 1 <= first <= last <= RANGE_LAST:
        raise ValueError(f'stage range {text} must lie within 1-{RANGE_LAST}; 6, rc6 and abort run alone')
    return [str(i) for i in range(first, last + 1)]


def stage_arg(text):
    """argparse type of remote --stage: a REMOTE_STAGES name or a range A-B within 1-5."""
    if text in REMOTE_STAGES:
        return text
    try:
        stage_range(text)
    except ValueError as error:
        raise argparse.ArgumentTypeError(str(error)) from None
    return text


def parse_panic_list(text):
    """QUERIES['panic-list'] -> (Surface clock or None, [(mtime, name)]); names outside PANIC_NAME_RE dropped."""
    lines = [l.strip() for l in text.splitlines() if l.strip()]
    if not lines or not UINT_RE.match(lines[0]):
        return None, []
    entries = []
    for entry in lines[1:]:
        mtime, _, name = entry.partition(' ')
        if UINT_RE.match(mtime) and PANIC_NAME_RE.match(name):
            entries.append((int(mtime), name))
    return int(lines[0]), entries


def known_panics(since):
    """Report names an earlier evidence directory already holds (files anywhere below it, liveness.json list)."""
    if since is None:
        return set()
    names = {p.name for p in since.rglob('*.panic')}
    for path in since.rglob('liveness.json'):
        try:
            names.update(json.loads(path.read_text()).get('panics') or ())
        except (ValueError, AttributeError):
            pass
    return names


def parse_panic(data):
    """A Kernel-*.panic report (one JSON header line, one JSON body line) -> reason and the BigSurfXe frames."""
    head, _, body = data.partition(b'\n')
    out = {'timestamp': None, 'reason': None, 'frames': [], 'error': None}
    try:
        out['timestamp'] = json.loads(head).get('timestamp')
        text = json.loads(body)['macOSPanicString']
    except (ValueError, KeyError, TypeError, AttributeError) as error:
        out['error'] = f'not a panic report: {error}'
        return out
    lines = text.splitlines()
    out['reason'] = lines[0].strip() if lines else ''
    out['frames'] = [l.strip() for l in lines if l.strip().startswith('0x') and f' {PANIC_KEXT} : ' in l]
    return out


def stage_admission(stage, state, highest, results=None, close=False):
    """Whether `stage` (1..6, 7 = R, 8 = U, 99 = abort) may be requested now; returns (ok, reason).

    U (D2, profile d2): stage 8 with close=False is debug.bigsurfxe_uapi=1 (open the window), close=True is =0.
    `results` (parse_results), when given, adds what the state string cannot show: the open needs stage 5 passed,
    R not failed and no earlier window (results[8] == 0); a build without U (8 results) refuses it. What only the
    kext knows (guard written this session, gate quiet) stays the kext's refusal."""
    kind = state['kind']
    if kind in ('quarantined', 'guarded', 'released', 'running'):
        return False, f'state {kind} refuses every request until reboot/clear-guard'
    if kind == 'open':   # the window is open: only its close; 6, 99 and R are refused EBUSY (reason=uapi-open)
        return stage == STAGE_U and close, f'state open takes only the window close, not {stage}'
    if stage == STAGE_U:
        if close:
            return False, f'the window is not open (state {kind})'
        if results is not None and len(results) <= STAGE_U:
            return False, 'this build has no sub-stage U (profile d1)'
        if results is not None and (results[5] != 1 or results[STAGE_R] < 0 or results[STAGE_U] != 0):
            return False, f'U needs stage 5 passed, R not failed and no earlier window (results {results})'
        return kind == 'armed-idle' and highest == 5, f'U opens from armed-idle after stage 5 (state {kind}, highest {highest})'
    if kind == 'released-held':   # released by sleep/power before the handback: only the abort (99) hands back
        return stage == 99, f'state released-held takes only the abort (99), not {stage}'
    if stage == 99:   # StageMachine::requestStage: Gated, Failed, or ArmedIdle once the device was touched (stage >= 2)
        return kind in ('gated', 'failed') or (kind == 'armed-idle' and highest >= 2), \
            f'abort needs a gated/failed session or armed-idle after stage 2 (state {kind}, highest {highest})'
    if stage == 7:
        return highest == 5 and kind in ('armed-idle', 'gated'), f'rc6 needs highest 5 (highest {highest})'
    if stage == 6:   # a Failed session takes only abort (99)
        return kind in ('armed-idle', 'gated') and highest >= 1, \
            f'stage 6 needs stage 1 passed and no failed stage (state {kind}, highest {highest})'
    if kind not in ('armed-idle', 'gated'):
        return False, f'stage {stage} needs armed-idle or gated, state is {kind}'
    if kind == 'gated' and state['stage'] != highest:
        return False, f'gated at {state["stage"]} but highest {highest}'
    return highest == stage - 1, f'stage {stage} runs one at a time after {stage - 1} (highest {highest})'


class LoggedTransport:
    """Wraps the stage-xe transport and records every command (stdin redacted) into commands.jsonl."""

    def __init__(self, inner, path):
        self.inner = inner
        self.path = path
        self.host = getattr(inner, 'host', None)
        self.sudo_password = getattr(inner, 'sudo_password', None)

    def run(self, command, data=None, timeout=300, secret=False):
        started = time.monotonic()
        result = self.inner.run(command, data=data, timeout=timeout, secret=secret)
        with open(self.path, 'a') as stream:
            stream.write(json.dumps({'command': command,
                                     'stdin': '<sudo password>' if secret else (f'<{len(data)} bytes>' if data else None),
                                     'exit': result.returncode, 'seconds': round(time.monotonic() - started, 3),
                                     'stdout_bytes': len(result.stdout or b'')}) + '\n')
        return result


class Remote:
    """One `remote` run against the Surface: prechecks, request, poll, capture, parse."""

    def __init__(self, root, output, args, transport, tool, sleep=time.sleep, clock=time.monotonic):
        self.root, self.output, self.args, self.tool = root, output, args, tool
        self.t = LoggedTransport(transport, output / 'commands.jsonl')
        self.sleep, self.clock = sleep, clock
        self.raw = output / 'raw'
        self.raw.mkdir()
        self.count = 0
        self.steps = []

    def query(self, name, timeout=300):
        result = self.t.run(QUERIES[name], timeout=timeout)
        self.count += 1
        (self.raw / f'{self.count:03d}-{name}.out').write_bytes(result.stdout or b'')
        return result

    def save(self, rel, data):
        path = self.output / rel
        path.parent.mkdir(parents=True, exist_ok=True)
        if isinstance(data, (bytes, bytearray)):
            path.write_bytes(bytes(data))
        else:
            path.write_text(json.dumps(data, indent=2, default=str) + '\n')
        return path

    def record(self, name, title, status, details=None, evidence=None):
        self.steps.append({'step': name, 'title': title, 'status': status, 'details': details, 'evidence': evidence})
        print(f'[{status:>7}] {name}: {title}', flush=True)

    # -- reads -------------------------------------------------------------
    def snapshot(self, label):
        """Registry plist, sysctl strings and results; saved under <label>/."""
        ioreg = self.query('service')
        self.save(f'{label}/ioreg.plist', ioreg.stdout or b'')
        out = {'ioreg_exit': ioreg.returncode, 'view': None, 'view_error': None, 'present': False}
        try:
            entries = parse_ioreg_entries(ioreg.stdout or b'')
            out['present'] = any(e.get('IOObjectClass') == 'BigSurfXe' or e.get('IOClass') == 'BigSurfXe'
                                 for e in entries)
            if out['present']:
                out['view'] = parse_ioreg(ioreg.stdout)
        except FormatError as error:
            out['view_error'] = str(error)
        try:
            out['sysctl'] = self.tool['read_sysctls'](self.t)
        except self.tool['StageError'] as error:
            out['sysctl'], out['sysctl_error'] = None, str(error)
        out['results'] = self.tool['read_results'](self.t)
        self.save(f'{label}/sysctl.json', {'sysctl': out['sysctl'], 'results': out['results']})
        return out

    def prechecks(self, stage, close=False, everyday_suite=False):
        """The PLAN.md 6.2 run conditions. `stage` None skips RUN-STATE (a D2 test inside an open window, whose
        admission the caller checks); stage 8 (U) passes the results and `close` to stage_admission."""
        checks = []
        self.boot = None

        def add(check, ok, value, details=None):
            checks.append({'check': check, 'pass': bool(ok), 'value': value, 'details': details})

        lease_text = (self.query('lease').stdout or b'').decode(errors='replace').strip()
        try:
            holder = json.loads(lease_text).get('holder') if lease_text else None
        except ValueError:
            holder = '<unreadable>'
        add('RUN-LEASE', holder == self.args.lease_holder, holder, f'lease must be held by {self.args.lease_holder}')
        if everyday_suite:
            # Boot-time display ownership and power settings govern D1 stage
            # transitions. A suite attaches to the running desktop's open uAPI.
            self.before = self.snapshot('before')
            pid = (self.query('windowserver-pid').stdout or b'').strip()
            self.ws_pid = int(pid) if pid.isdigit() else None
            add('RUN-WINDOWSERVER', self.ws_pid, self.ws_pid, 'WindowServer is running')
            return checks
        boot = self.tool['read_boot_args'](self.t)
        tokens = boot['running'].split()
        ram = getattr(self.args, 'ram_scanout', False)
        self.ram_facts = None
        if ram:
            names = [t.split('=', 1)[0] for t in tokens]
            missing = [t for t in RAM_BOOT_ARGS if t not in tokens] + [f'{w}=...' for w in GGTT_WINDOW_ARGS
                                                                      if w not in names]
            add('RUN-BOOTARGS-RAM-XE', not missing, boot['running'],
                f'#102 combined boot: needs {" ".join(missing) or "nothing more"} (tlbto_us=0 not required)')
        else:
            add('RUN-BOOTARGS-TLBTO', 'tlbto_us=0' in tokens, boot['running'], 'kern.bootargs must keep tlbto_us=0')
        add('RUN-BOOTARGS-NO-V', '-v' not in tokens, boot['running'], 'no -v in a D1 boot (A40 item 3, #36)')
        add('RUN-BOOTARGS-ARMED', 'bigsurfxe=1' in tokens, boot['running'], 'the kext declines without bigsurfxe=1')
        allowed = self.tool['RAM_SCANOUT_PREFIXES'] if ram else ()
        self.fb_adopt = fb_adopt_boot(tokens, ram)
        conflicts = [t for t in tokens if any(t.split('=', 1)[0].startswith(p) for p in self.tool['CONFLICTING_PREFIXES'])
                     and not any(t.split('=', 1)[0].startswith(p) for p in allowed)
                     and not (self.fb_adopt and t == FB_ADOPT_ARG)]
        add('RUN-BOOTARGS-NO-CONFLICT', not conflicts, conflicts, 'no other lane\'s test boot-args in a D1 boot'
            + (' (DisplayEarly\'s bigsurf-ram*/bigsurf-ggtt-* allowed: --ram-scanout; bigsurf-display=2 with '
               'bigsurf-ram-xe=1)' if ram else ''))
        if boot['nvram'] is not None and boot['nvram'].split() != tokens:
            add('RUN-BOOTARGS-NVRAM-NOTE', True, boot['nvram'], 'NVRAM boot-args differ from this boot (next boot only)')
        try:
            clock = parse_uptime((self.query('clock').stdout or b'').decode(errors='replace'))
            self.boot = clock
            add('RUN-UPTIME', clock['uptime_s'] >= UPTIME_MIN_S, clock['uptime_s'], f'uptime >= {UPTIME_MIN_S} s')
        except FormatError as error:
            add('RUN-UPTIME', False, None, str(error))
        try:
            wrangler = parse_ioreg_entries(self.query('gpuwrangler').stdout or b'')
            tgp = tgp_value(find_key(wrangler, 'debug-gpus'))
            add('RUN-GPUWRANGLER-TGP', tgp is not None, tgp, 'AppleGPUWrangler debug-gpus tgp present (#36)')
        except FormatError as error:
            add('RUN-GPUWRANGLER-TGP', False, None, str(error))
        pm = parse_pmset((self.query('pmset').stdout or b'').decode(errors='replace'))
        add('RUN-PMSET', pm['displaysleep'] == 0 and pm['sleep'] == 0, pm, 'pmset -g displaysleep 0 and sleep 0')
        held = (self.query('display-assertion').stdout or b'').decode(errors='replace').strip()
        add('RUN-SCREENSAVER', held.isdigit() and int(held) > 0, held,
            'PreventUserIdleDisplaySleep assertion held (caffeinate -d from surface.py), so the idle screen saver and lock do not start')
        names = [n.strip() for n in (self.query('processes').stdout or b'').decode(errors='replace').splitlines()]
        readers = sorted({n for n in names if n and (n.rsplit('/', 1)[-1] in CONFIG_READERS)})
        add('RUN-NO-CONFIG-READERS', not readers, readers, 'no kmutil/kextload/system_profiler/ioreg running')
        self.before = self.snapshot('before')
        view = self.before['view']
        add('RUN-SERVICE', view is not None, view['state'] if view else self.before.get('view_error'),
            'one BigSurfXe service under IOResources')
        if ram:
            try:
                entries = parse_ioreg_entries(self.query('display-early').stdout or b'')
                ok, self.ram_facts, problems = ram_facts(entries, tokens)
            except FormatError as error:
                ok, problems = False, [str(error)]
            uapi = (view or {}).get('uapi') if view else None
            if uapi is None:
                ok, problems = False, problems + ['no BigSurfXeUapi (a d2 kit counts gt-resets)']
            elif uapi.get('gt-resets') != 0:
                ok, problems = False, problems + [f'gt-resets {uapi.get("gt-resets")} (must stay 0)']
            add('RUN-RAM-SCANOUT', ok, self.ram_facts, '; '.join(problems) or
                'DisplayEarly redirected, yielded GFX0, contract 1, power idle, window = boot args; gt-resets 0')
        if stage:
            highest = view['stage'] if view else None
            results = self.before.get('results') if stage == STAGE_U else None
            ok, reason = stage_admission(stage, view['state'], highest, results, close) if view \
                else (False, 'no service')
            add('RUN-STATE', ok, {'state': view['state'] if view else None, 'highest': highest}, reason)
        try:
            framebuffers = parse_ioreg_entries(self.query('bigsurf-framebuffer').stdout or b'')
            adopted, others = adopted_framebuffers(framebuffers)
            if self.fb_adopt:
                add('RUN-NO-BIGSURF-FRAMEBUFFER', not others and adopted <= 1, {'adopted': adopted, 'other': others},
                    'only the #44 adopted-early-ram BigSurfFramebuffer (no GFX0 open; glue-plan.md 9.3)')
            else:
                add('RUN-NO-BIGSURF-FRAMEBUFFER', not framebuffers, len(framebuffers),
                    'drivers/Display must not own the scanout (glue-plan.md 9.3)')
            ondrv = parse_ioreg_entries(self.query('iondrv').stdout or b'')
            if self.fb_adopt:
                add('RUN-IONDRV', bool(ondrv) or adopted == 1, {'iondrv': len(ondrv), 'adopted': adopted},
                    'IONDRVFramebuffer or the adopted BigSurfFramebuffer present (liveness baseline)')
            else:
                add('RUN-IONDRV', bool(ondrv), len(ondrv), 'IONDRVFramebuffer present (liveness baseline)')
        except FormatError as error:
            add('RUN-IONDRV', False, None, str(error))
        try:
            cpu = parse_windowserver_cpu((self.query('windowserver-cpu', 60).stdout or b'').decode(errors='replace'))
        except (FormatError, ValueError) as error:
            cpu, why = None, str(error)
        else:
            why = 'WindowServer not running'
        if cpu is None:
            add('RUN-WINDOWSERVER-CPU', False, None, why)
            self.ws_pid = None
        else:
            busy = max(cpu['mean'], cpu['cputime_percent'])
            add('RUN-WINDOWSERVER-CPU', busy < WINDOWSERVER_CPU_LIMIT, busy,
                dict(cpu, limit=WINDOWSERVER_CPU_LIMIT, rule='max(mean %cpu, cputime delta) over 5 s'))
            self.ws_pid = cpu['pid']
        return checks

    # -- stage -------------------------------------------------------------
    def poll(self, index, wdog, close=False):
        """Poll the sysctls every POLL_S until the stage settles or wdog + 30 s pass (glue-plan.md 2.8).
        `close`: the U window close, which settles when the state leaves running/open (results[8] stays 1)."""
        deadline = self.clock() + wdog + POLL_GRACE_S
        polls = []
        target = 6 if index == 99 else index
        while True:
            entry = {'t': round(self.clock(), 3)}
            try:
                entry['sysctl'] = self.tool['read_sysctls'](self.t)
            except self.tool['StageError'] as error:
                entry['error'] = str(error)
            entry['results'] = self.tool['read_results'](self.t)
            polls.append(entry)
            with open(self.output / 'poll.jsonl', 'a') as stream:
                stream.write(json.dumps(entry) + '\n')
            settled, why = self.settled(entry, target, close)
            if settled:
                return polls, why
            if self.clock() >= deadline:
                return polls, 'timeout'
            self.sleep(POLL_S)

    @staticmethod
    def settled(entry, target, close=False):
        state_text = (entry.get('sysctl') or {}).get('state')
        if state_text is None:
            return True, 'service-absent'
        try:
            state = parse_state(state_text)
        except FormatError:
            return True, 'bad-state'
        if state['kind'] == 'running':
            return False, None
        if state['kind'] in ('quarantined', 'guarded', 'released', 'released-held', 'failed'):
            return True, state['kind']
        if close:
            return (state['kind'] != 'open', 'closed' if state['kind'] != 'open' else None)
        results = entry.get('results')
        if results and results[target] != 0:
            return True, 'result'
        return False, None

    # -- log ---------------------------------------------------------------
    def logs(self):
        show = self.query('log-show', 900)
        self.save('log-show.ndjson', show.stdout or b'')
        ring = self.tool['read_log_ring'](self.t)
        self.save('log-ring.bin', ring or b'')
        out = {'log_show_exit': show.returncode}
        try:
            out['show'] = parse_log_ndjson((show.stdout or b'').decode(errors='replace'), strict_events=False)
        except FormatError as error:
            out['show'], out['show_error'] = None, str(error)
        text = (ring or b'').replace(b'\0', b'').decode(errors='replace')
        out['ring'] = parse_log_text(text, strict_events=False) if ring is not None else None
        out['kmsg'] = kmsg_lines(ring) if ring is not None else None
        return out

    # -- --wait-uptime and collect ------------------------------------------
    def wait_uptime(self, seconds):
        """Poll every WAIT_UPTIME_POLL_S until the Surface uptime (computed there) reaches `seconds`; at most
        WAIT_UPTIME_CAP_S. The prechecks run either way (RUN-UPTIME judges)."""
        deadline = self.clock() + WAIT_UPTIME_CAP_S
        samples = []
        while True:
            text = (self.query('uptime').stdout or b'').decode(errors='replace').strip()
            uptime = int(text) if INT_RE.match(text) else None
            samples.append({'t': round(self.clock(), 3), 'uptime_s': uptime, 'raw': None if uptime is not None else text})
            if uptime is not None and uptime >= seconds:
                ok = True
                break
            if self.clock() + WAIT_UPTIME_POLL_S > deadline:
                ok = False
                break
            self.sleep(WAIT_UPTIME_POLL_S)
        self.save('uptime-wait.json', {'target_s': seconds, 'reached': ok, 'samples': samples})
        self.record('wait-uptime', f'uptime >= {seconds} s (last {samples[-1]["uptime_s"]})',
                    'pass' if ok else 'fail', evidence='uptime-wait.json')
        return ok

    def collect_panics(self, since):
        """Copy the kernel panic reports younger than PANIC_WINDOW_S that `since` does not hold into panics/."""
        now, entries = parse_panic_list((self.query('panic-list').stdout or b'').decode(errors='replace'))
        known = known_panics(since)
        reports = []
        for mtime, name in sorted(entries, reverse=True):   # newest first
            if now is None or now - mtime > PANIC_WINDOW_S or name.rsplit('/', 1)[-1] in known:
                continue
            got = self.t.run(f'cat {shlex.quote(PANIC_DIR + "/" + name)}', timeout=120)
            data = got.stdout or b''
            name = name.rsplit('/', 1)[-1]
            self.save(f'panics/{name}', data)
            reports.append(dict(parse_panic(data), name=name, mtime=mtime, exit=got.returncode,
                                sha256=hashlib.sha256(data).hexdigest()))
        return reports


def xe_dmesg_lines(text):
    """The dmesg lines of xe, DRM, the kext, the shim, the GuC, job timeouts and resets, in order."""
    return [line for line in text.splitlines() if XE_DMESG_RE.search(line)]


def kmsg_lines(ring, before=None):
    """The `BigSurfXe: kmsg` lines of a log ring read, from the prefix on, in order; with `before` (an earlier read
    of the same ring), only the lines it did not hold yet (each line carries its t_ms, so a repeat is a re-read)."""
    def lines(raw):
        text = (raw or b'').replace(b'\0', b'').decode(errors='replace')
        return [line[line.index(KMSG_PREFIX):].rstrip() for line in text.splitlines() if KMSG_PREFIX in line]
    seen = {}
    for line in lines(before):
        seen[line] = seen.get(line, 0) + 1
    out = []
    for line in lines(ring):
        if seen.get(line):
            seen[line] -= 1
        else:
            out.append(line)
    return out


def kmsg_section(lines):
    """summary.txt lines listing the kmsg lines (the last XE_DMESG_SUMMARY_MAX)."""
    shown = lines[-XE_DMESG_SUMMARY_MAX:]
    out = ['', f'xe kernel messages, notice and above (log ring, {len(lines)} line(s)'
           + (f', last {len(shown)} shown' if len(shown) < len(lines) else '') + '):']
    return out + ([f'  {line}' for line in shown] or ['  none'])


def capture_dmesg(run):
    """Read-only `dmesg` into dmesg.txt; returns the record for report.json (the matching lines included)."""
    password = getattr(run.t, 'sudo_password', None)
    command = DMESG_COMMAND if password else DMESG_COMMAND_NOPASS
    result = run.t.run(command, data=(password + '\n').encode() if password else None, timeout=120,
                       secret=bool(password))
    data = result.stdout or b''
    run.save('dmesg.txt', data)
    lines = xe_dmesg_lines(data.decode(errors='replace'))
    run.record('dmesg', f'dmesg: {len(lines)} xe kernel message line(s)', 'pass' if result.returncode == 0 else 'fail',
               evidence='dmesg.txt')
    return {'command': command, 'exit': result.returncode, 'bytes': len(data), 'xe_lines': lines,
            'stderr': (result.stderr or b'').decode(errors='replace').strip()[-400:]}


def merge_events(logs):
    """v1 events from log show and the kext ring, merged by seq; conflicts and unknown events reported."""
    by_seq, conflicts = {}, []
    for source in ('show', 'ring'):
        parsed = logs.get(source)
        for event in (parsed or {}).get('events', []):
            known = by_seq.get(event['seq'])
            if known is None:
                by_seq[event['seq']] = dict(event, source=source)
            elif known['text'] != event['text']:
                conflicts.append({'seq': event['seq'], 'show': known['text'], 'ring': event['text']})
    events = [by_seq[s] for s in sorted(by_seq)]
    unknown = sorted({e['ev'] for e in events if e['ev'] not in EVENTS})
    return events, conflicts, unknown


def uapi_refusals(events, prior=None):
    """The gate's logged refusals (ev=uapi-refused), in log order: [{cmd, n, errno, seq}]. A word logged twice or an
    ordinal out of order is a kernel bug the caller reports (`problems`). A run inside a boot may see only a
    suffix of the bounded ring. Seed the sequence with the visible refusals before the run."""
    earlier = [e['pairs'] for e in (prior or ()) if e['ev'] == 'uapi-refused']
    seen = {int(p['cmd'], 16) for p in earlier}
    previous = int(earlier[-1]['n']) if earlier else None
    if previous is None and (prior is None or (prior and prior[0]['seq'] == 1)):
        previous = 0
    out, problems = [], []
    for e in events:
        if e['ev'] != 'uapi-refused':
            continue
        cmd, n = int(e['pairs']['cmd'], 16), int(e['pairs']['n'])
        if cmd in seen:
            problems.append({'seq': e['seq'], 'problem': f'cmd 0x{cmd:x} logged twice'})
        if previous is not None and n != previous + 1:
            problems.append({'seq': e['seq'], 'problem': f'n={n} after {previous} refusal(s)'})
        previous = n
        seen.add(cmd)
        out.append({'cmd': cmd, 'n': n, 'errno': -e['rc'], 'seq': e['seq']})
    return out, problems


def run_flags(view, events, index):
    """Flags for the requested stage from the after-registry and this run's events (PLAN.md 6.5, A37, A40)."""
    target = 6 if index == 99 else index
    stages = (view or {}).get('stages', {}) if view else {}
    if index == 0:  # collect: the whole boot
        dicts, mine = list(stages.values()), list(events)
    else:
        stage_dict = stages.get(target)
        dicts = [stage_dict] if stage_dict is not None else []
        mine = ([e for e in events if e['seq'] >= stage_dict['seq-begin']] if stage_dict is not None
                else [e for e in events if e['stage'] == target])
    kinds = [event_kind(e) for e in mine]
    flags = set()
    if (view and view.get('cfg') and view['cfg']['over-1ms'] > 0) or 'cfg-slow' in kinds:
        flags.add('cfg-slow')
    if 'cfg-refused' in kinds:
        flags.add('cfg-refused')
    if 'gfx0-busy' in kinds or any(d.get('gfx0-holders') for d in dicts) or \
            any(e['pairs'].get('what') == 'gfx0-busy' for e in mine):
        flags.add('gfx0-busy')
    if 'wdog' in kinds:
        flags.add('wdog')
    if 'uapi-overrun' in kinds:
        flags.add('uapi-overrun')
    if 'uapi-refused' in kinds:
        flags.add('uapi-refused')
    if any(e['pairs'].get('what') == 'uapi-node-publish' for e in mine):
        flags.add('uapi-node-publish')
    # The device file opened, but sandboxed callers lack their IOKit route.
    if any(d.get('drm-register') == 0 and isinstance(d.get('accel'), int) and d['accel'] != 1 for d in dicts
           if d and 'accel' in d):
        flags.add('uapi-no-accel')
    if any(d.get('late-gate') for d in dicts) or any(k == 'late' and 'gate' in e['pairs'] for k, e in zip(kinds, mine)):
        flags.add('late-gate')
    if any(e['pairs'].get('park') == 'forever' or e['pairs'].get('parked') == 'forever' for e in mine):
        flags.add('park-forever')
    if any(k == 'scanout' and e['rc'] < 0 for k, e in zip(kinds, mine)):
        flags.add('scanout-changed')
    return sorted(flags), mine


def registry_sysctl_rows(snap):
    """REGISTRY-SYSCTL-AGREE: registry state/stage/results equal the sysctl strings and opaque results."""
    view, sysctl, results = snap.get('view'), snap.get('sysctl'), snap.get('results')
    if view is None or not sysctl or sysctl.get('state') is None:
        return 'missing', 'service or sysctls absent'
    problems = []
    try:
        if parse_state(sysctl['state']) != view['state']:
            problems.append(f'state {sysctl["state"]} vs registry {view["raw"]["BigSurfXeState"]}')
        if sysctl.get('stage') is None or int(sysctl['stage']) != view['stage']:
            problems.append(f'stage {sysctl.get("stage")} vs registry {view["stage"]}')
        if results is not None and results != view['results']:
            problems.append(f'results {results} vs registry {view["results"]}')
        if sysctl.get('summary') is not None:
            summary = parse_summary(sysctl['summary'])
            if summary != {s: view['results'][s] for s in range(1, len(view['results'])) if s in summary}:
                problems.append(f'summary {sysctl["summary"]} vs registry results')
    except (FormatError, ValueError) as error:
        problems.append(str(error))
    return ('fail', '; '.join(problems)) if problems else ('pass', 'state, stage, results and summary agree')


def log_rows(logs, events, conflicts, unknown, view, index):
    rows = []
    parsed = [p for p in (logs.get('show'), logs.get('ring')) if p]
    errors = sum(len(p['errors']) for p in parsed)
    problems = check_sequence(events)
    if not parsed:
        rows.append(('LOG-V1', 'missing', 'neither log show nor the ring returned v1 lines'))
    elif errors or problems or conflicts:
        rows.append(('LOG-V1', 'fail', f'{errors} format error(s), {len(problems)} sequence problem(s), '
                                        f'{len(conflicts)} show/ring conflict(s)'))
    else:
        note = f'; events outside the v1 set: {", ".join(unknown)}' if unknown else ''
        rows.append(('LOG-V1', 'pass', f'{len(events)} v1 event(s), sequence contiguous{note}'))
    if index in (0, None):
        return rows
    target = 6 if index == 99 else index
    stage_dict = (view or {}).get('stages', {}).get(target) if view else None
    if stage_dict is None:
        rows.append(('LOG-REGISTRY-AGREE', 'missing', f'no stage {target} dictionary in the registry'))
        return rows
    seqs = {e['seq']: e for e in events}
    begin, end = seqs.get(stage_dict['seq-begin']), seqs.get(stage_dict['seq-end'])
    why = []
    if begin is None or end is None:
        why.append(f'seq {stage_dict["seq-begin"]}..{stage_dict["seq-end"]} not both in the log')
    else:
        if event_kind(begin) not in ('begin', 'abort'):
            why.append(f'seq-begin {begin["seq"]} is ev={begin["ev"]}')
        if end['rc'] != stage_dict['result']:
            why.append(f'seq-end rc {end["rc"]} but result {stage_dict["result"]}')
    rows.append(('LOG-REGISTRY-AGREE', 'fail' if why else 'pass',
                 '; '.join(why) or f'seq {stage_dict["seq-begin"]}..{stage_dict["seq-end"]} match the stage dictionary'))
    return rows


def remote(root, args, transport=None, tool=None, sleep=time.sleep, clock=time.monotonic):
    """Run one D1 stage (or collect) on the Surface; returns (exit code, summary). 0 pass, 1 not pass, 3 refused."""
    if getattr(args, 'uapi', None):
        return remote_uapi(root, args, transport, tool, sleep, clock)
    if getattr(args, 'window', None):
        raise SystemExit('--window belongs to --uapi close')
    if args.stage not in REMOTE_STAGES:
        return remote_range(root, args, transport, tool, sleep, clock)
    if args.output.exists():
        raise SystemExit(f'output must not exist: {args.output}')
    index = REMOTE_STAGES[args.stage]
    since = getattr(args, 'since', None)
    if since is not None and index:
        raise SystemExit('--since belongs to --stage collect')
    if since is not None and not since.is_dir():
        raise SystemExit(f'--since must be an evidence directory: {since}')
    if getattr(args, 'wait_uptime', 0) and not index:
        raise SystemExit('--wait-uptime belongs to a stage with prechecks, not collect')
    if getattr(args, 'ram_scanout', False) and getattr(args, 'scan_full', None) is not None:
        raise SystemExit('--scan-full is refused with --ram-scanout: the RAM facts force the full scan '
                         '(requested-full=0)')
    output = args.output.resolve()
    output.mkdir(parents=True)
    if tool is None:
        tool = runpy.run_path(str(root / 'tools/stage-xe.py'))
    if transport is None:
        transport = tool['make_transport'](args.host, args.access)
    run = Remote(root, output, args, transport, tool, sleep, clock)
    started = clock()
    rows = []
    request = polls = None
    settle = None
    checks = []
    if index:
        if getattr(args, 'wait_uptime', 0):
            run.wait_uptime(args.wait_uptime)
        checks = run.prechecks(index)
        if precheck_rows(run, args, checks, rows, 'PLAN.md 6.2 run conditions', admission=frozenset()):
            return finish(run, args, index, rows, checks, None, None, None, None, started, refused=True)
        wdog = STAGE_WDOG_S.get(6 if index == 99 else index, 60)
        if args.wdog:
            record = tool['sysctl_write'](run.t, 'wdog', args.wdog, args.sudo)
            run.save('wdog.json', record)
            if not record['ok']:
                rows.append(('STAGE-REQUEST', 'fail', f'wdog override refused: {record["stderr"]}'))
                return finish(run, args, index, rows, checks, None, None, None, None, started)
            wdog = args.wdog
        if getattr(args, 'scan_full', None) is not None:
            # debug.bigsurfxe_ggtt_scan_full selects the full [0, GUC_GGTT_TOP) scan for stage 2a.
            record = tool['sysctl_write'](run.t, 'ggtt_scan_full', args.scan_full, args.sudo)
            run.save('scan-full.json', record)
            if not record['ok']:
                rows.append(('STAGE-REQUEST', 'fail', f'ggtt_scan_full write refused: {record["stderr"]}'))
                return finish(run, args, index, rows, checks, None, None, None, None, started)
        request = tool['request_stage'](run.t, 'abort' if index == 99 else ('rc6' if index == 7 else index), args.sudo)
        run.save('request.json', request)
        rows.append(('STAGE-REQUEST', 'pass' if request['ok'] else 'fail',
                     request['command'] if request['ok'] else f'exit {request["exit"]}: {request["stderr"]}'))
        run.record('request', f'sysctl write for stage {args.stage}', 'pass' if request['ok'] else 'fail',
                   evidence='request.json')
        if request['ok']:
            polls, settle = run.poll(index, wdog)
            rows.append(('STAGE-COMPLETE', 'fail' if settle in ('timeout', 'service-absent', 'bad-state') else 'pass',
                         f'{settle} after {len(polls)} poll(s)'))
            run.record('poll', f'poll until settled (wdog {wdog} s + {POLL_GRACE_S} s)',
                       'pass' if settle not in ('timeout', 'service-absent', 'bad-state') else 'fail',
                       evidence='poll.jsonl')
    else:
        run.before = None
        run.ws_pid = None
        # #44 H3: collect runs no prechecks, so read the adopt boot here for LIVENESS-IONDRV.
        run.fb_adopt = fb_adopt_boot(tool['read_boot_args'](run.t)['running'].split(),
                                     getattr(args, 'ram_scanout', False))
    after = run.snapshot('after')
    logs = run.logs()
    run.record('capture', 'registry, sysctls, log show and log ring after the stage', 'pass',
               evidence='after/')
    dmesg = capture_dmesg(run)
    liveness = capture_liveness(run)
    if index == 0:
        boot = tool['read_boot_args'](run.t)
        liveness['boot_args'] = boot
        liveness['lease'] = (run.query('lease').stdout or b'').decode(errors='replace').strip()
        liveness['panics'] = (run.query('panics').stdout or b'').decode(errors='replace').split()
        reports = run.collect_panics(since)
        rows.append(('PANIC-REPORT', 'info' if reports else 'pass',
                     f'{len(reports)} report(s); newest {reports[0]["name"]}: {reports[0]["reason"]}' if reports
                     else f'none (last {PANIC_WINDOW_S // 3600} h' + (f', not in {since}' if since else '') + ')'))
        run.save('liveness.json', liveness)
        return finish(run, args, index, rows, checks, request, polls, after, logs, started, liveness=liveness,
                      settle=settle, extra={'panic_reports': reports, 'since': str(since) if since else None,
                                            'dmesg': dmesg})
    run.save('liveness.json', liveness)
    return finish(run, args, index, rows, checks, request, polls, after, logs, started, liveness=liveness,
                  settle=settle, extra={'dmesg': dmesg})


def remote_range(root, args, transport=None, tool=None, sleep=time.sleep, clock=time.monotonic):
    """`remote --stage A-B`: stages A..B in order into <output>-sN, RANGE_PAUSE_S apart, stopping at the first
    one that does not pass (failure, refusal or liveness loss). Returns the last run's exit code."""
    try:
        stages = stage_range(args.stage)
    except ValueError as error:
        raise SystemExit(str(error)) from None
    if getattr(args, 'wdog', 0):
        raise SystemExit('--wdog is a per-stage override; run that stage alone')
    if getattr(args, 'since', None) is not None:
        raise SystemExit('--since belongs to --stage collect')
    outputs = [Path(f'{args.output}-s{stage}') for stage in stages]
    taken = [str(p) for p in outputs if p.exists()]
    if taken:
        raise SystemExit(f'output must not exist: {", ".join(taken)}')
    if tool is None:
        tool = runpy.run_path(str(root / 'tools/stage-xe.py'))
    if transport is None:
        transport = tool['make_transport'](args.host, args.access)
    runs = []
    for number, (stage, output) in enumerate(zip(stages, outputs)):
        if number:
            sleep(RANGE_PAUSE_S)
        one = argparse.Namespace(**vars(args))
        one.stage, one.output = stage, output
        code, summary = remote(root, one, transport, tool, sleep, clock)
        lost = [r['check'] for r in summary['acceptance'] if r['check'].startswith('LIVENESS-') and r['status'] == 'fail']
        runs.append({'stage': stage, 'output': str(output), 'exit': code, 'verdict': summary['verdict'],
                     'liveness_lost': lost})
        if code != 0:
            break
    lines = ['', f'BigSurfXe remote stages {args.stage}:']
    for item in runs:
        why = 'pass' if item['exit'] == 0 else ('refused' if item['exit'] == 3 else 'fail')
        lines.append(f'  s{item["stage"]}  exit {item["exit"]}  {why:7} verdict={item["verdict"]}'
                     + (f' liveness-lost={",".join(item["liveness_lost"])}' if item['liveness_lost'] else '')
                     + f'  {item["output"]}')
    lines += [f'  s{stage}  not run' for stage in stages[len(runs):]]
    print('\n'.join(lines))
    passed = len(runs) == len(stages) and runs[-1]['exit'] == 0
    return runs[-1]['exit'], {'passed': passed, 'stage': args.stage, 'runs': runs}


def capture_liveness(run):
    """WindowServer pid, IONDRVFramebuffer count and a second ssh round trip (the D1 liveness rows)."""
    liveness = {'windowserver_pid_before': run.ws_pid}
    pid_text = (run.query('windowserver-pid').stdout or b'').decode(errors='replace').split()
    liveness['windowserver_pid_after'] = int(pid_text[0]) if pid_text and pid_text[0].isdigit() else None
    try:
        liveness['iondrv'] = len(parse_ioreg_entries(run.query('iondrv').stdout or b''))
        if getattr(run, 'fb_adopt', False):   # #44 H3: the adopted framebuffer is the display framebuffer
            liveness['adopted_framebuffer'] = adopted_framebuffers(
                parse_ioreg_entries(run.query('bigsurf-framebuffer').stdout or b''))[0]
            liveness['iondrv'] += liveness['adopted_framebuffer']
    except FormatError:
        liveness['iondrv'] = None
    echo = run.query('echo')
    liveness['ssh'] = echo.returncode == 0 and (echo.stdout or b'').strip() == b'bigsurfxe-alive'
    return liveness


def finish(run, args, index, rows, checks, request, polls, after, logs, started, refused=False, liveness=None,
           settle=None, extra=None):
    verdict, flags, mine, events, conflicts, unknown = None, [], [], [], [], []
    view = after['view'] if after else None
    if after is not None:
        events, conflicts, unknown = merge_events(logs)
        flags, mine = run_flags(view, events, index)
        if index:
            target = 6 if index == 99 else index
            if view is not None:
                summary = parse_summary(after['sysctl']['summary']) if after.get('sysctl') and \
                    after['sysctl'].get('summary') else None
                verdict = registry_verdict(view, target, summary)
                verdict['flags'] = sorted(set(verdict['flags']) | set(flags))
            else:
                verdict = {'verdict': 'inconsistent', 'flags': flags, 'reasons': ['no BigSurfXe service after']}
            rows.append(('STAGE-VERDICT', 'pass' if verdict['verdict'] == 'pass' else 'fail',
                         f'{verdict["verdict"]}: ' + ('; '.join(verdict['reasons']) or 'stage passed')))
            if getattr(args, 'ram_scanout', False):
                status, reason = ram_stage_row(view, target, getattr(run, 'ram_facts', None), mine,
                                               close=getattr(args, 'uapi', None) == 'close')
                rows.append(('RAM-SCANOUT-STAGE', status, reason))
        status, reason = registry_sysctl_rows(after)
        rows.append(('REGISTRY-SYSCTL-AGREE', status, reason))
        rows.extend(log_rows(logs, events, conflicts, unknown, view, index))
        if index:
            before_pid, after_pid = liveness['windowserver_pid_before'], liveness['windowserver_pid_after']
            rows.append(('LIVENESS-WINDOWSERVER', 'pass' if before_pid and before_pid == after_pid else 'fail',
                         f'pid {before_pid} -> {after_pid}'))
        rows.append(('LIVENESS-IONDRV', 'pass' if liveness['iondrv'] else 'fail',
                     f'{liveness["iondrv"]} IONDRVFramebuffer service(s)'
                     + (' incl. the adopted BigSurfFramebuffer' if 'adopted_framebuffer' in liveness else '')))
        rows.append(('LIVENESS-SSH', 'pass' if liveness['ssh'] else 'fail', 'second ssh round trip'))
    kmsg = (logs or {}).get('kmsg')
    if kmsg is not None:
        rows.append(('XE-KMSG', 'info', f'{len(kmsg)} line(s) in the log ring'))
    dmesg = (extra or {}).get('dmesg')
    if dmesg is not None:
        rows.append(('XE-DMESG', 'info', f'{len(dmesg["xe_lines"])} line(s)' +
                     ('' if dmesg['exit'] == 0 else f'; dmesg exit {dmesg["exit"]}: {dmesg["stderr"] or "no stderr"}')))
    table = [{'check': c, 'status': s, 'step': 'remote', 'reason': r} for c, s, r in rows]
    passed = not refused and bool(table) and all(r['status'] in ('pass', 'forced', 'info') for r in table)
    code = 3 if refused else (0 if passed else 1)
    hashes = {str(p.relative_to(run.output)): sha256(p) for p in sorted(run.output.rglob('*')) if p.is_file()}
    summary = {'passed': passed, 'refused_by_prechecks': refused, 'stage': args.stage,
               'verdict': verdict['verdict'] if verdict else ('refused' if refused else None),
               'flags': verdict['flags'] if verdict else flags,
               'forced_prechecks': [c['check'] for c in checks if c.get('forced')],
               'run_conditions_met': bool(checks) and all(c['pass'] for c in checks),
               'hardware_qualified': False, 'host': run.t.host,
               'steps': [{k: s[k] for k in ('step', 'status', 'title', 'evidence')} for s in run.steps],
               'acceptance': table}
    record = dict(summary, schema=1, tool='tools/test-gpu-xe.py remote', argv=sys.argv,
                  elapsed_s=round(run.clock() - started, 3), prechecks=checks, request=request,
                  polls=len(polls) if polls is not None else 0, settled=settle, verdict_detail=verdict,
                  before={k: v for k, v in (run.before or {}).items() if k != 'view'} if index else None,
                  registry_before=_view_summary((run.before or {}).get('view')) if index else None,
                  registry_after=_view_summary(view), sysctl_after=(after or {}).get('sysctl'),
                  results_after=(after or {}).get('results'),
                  log={'events': len(events), 'run_events': [e['text'] for e in mine],
                       'provisional': sorted({event_kind(e) for e in mine} & PROVISIONAL_EVENTS),
                       'unknown_events': unknown, 'conflicts': conflicts, 'kmsg': kmsg,
                       'errors': [err for p in (logs or {}).values() if isinstance(p, dict)
                                  for err in p.get('errors', [])]},
                  liveness=liveness, limitations=REMOTE_LIMITATIONS, **(extra or {}))
    record['evidence_sha256'] = hashes
    (run.output / 'report.json').write_text(json.dumps(record, indent=2, default=str) + '\n')
    (run.output / 'summary.json').write_text(json.dumps(summary, indent=2, default=str) + '\n')
    lines = [f'BigSurfXe remote stage {args.stage} on {run.t.host} -> {run.output}',
             f'passed={passed} verdict={summary["verdict"]} flags={",".join(summary["flags"]) or "-"} '
             f'run_conditions_met={summary["run_conditions_met"]} hardware_qualified=false', '', 'Prechecks:']
    lines += [f'  {"pass" if c["pass"] else ("forced" if c.get("forced") else "fail"):6} {c["check"]:26} '
              f'{json.dumps(c["value"], default=str)}' for c in checks]
    lines += ['', 'Verdicts:'] + [f'  {r["status"]:8} {r["check"]:22} {r["reason"]}' for r in table]
    for report in (extra or {}).get('panic_reports') or ():
        lines += ['', f'Panic report panics/{report["name"]} ({report["timestamp"] or report["mtime"]}):',
                  f'  reason: {report["reason"] if report["error"] is None else report["error"]}']
        if report['frames']:
            lines += [f'  {PANIC_KEXT} frames:'] + [f'    {frame}' for frame in report['frames']]
        else:
            lines.append(f'  no {PANIC_KEXT} frame in the backtrace')
    if kmsg is not None:
        lines += kmsg_section(kmsg)
    if dmesg is not None:
        shown = dmesg['xe_lines'][-XE_DMESG_SUMMARY_MAX:]
        lines += ['', f'xe kernel messages (dmesg.txt, {len(dmesg["xe_lines"])} line(s)'
                  + (f', last {len(shown)} shown' if len(shown) < len(dmesg['xe_lines']) else '') + '):']
        lines += [f'  {line}' for line in shown] or ['  none']
    (run.output / 'summary.txt').write_text('\n'.join(lines) + '\n')
    print('\n'.join(lines))
    return code, summary


def _view_summary(view):
    if not view:
        return None
    return {'state': view['state'], 'stage': view['stage'], 'results': view['results'],
            'stages': {str(k): v for k, v in view['stages'].items()},
            'cfg': view['cfg'], 'guard': view['guard'], 'scanout': view['scanout'], 'irq': view['irq']}


# ---------------------------------------------------------------------------
# Userspace tests run between remote --uapi open and remote --uapi close.

UAPI_POOL_COUNTERS = ('ttm-pages-live', 'page-pool-live')   # Pool sizes may grow during warmup and must agree across rounds 2 onward.
UAPI_QUIET_COUNTERS = ('opens-live', 'inflight', 'umaps-live', 'umap-bytes-live')
# A reset, wedge, timeout, IRQ leak or critical section pinned over 1 ms fails the run.
# Tests map only their own pages, so either page guard refusal also counts as a failure.
UAPI_FATAL_DELTAS = ('job-timeouts', 'wedged', 'gt-resets', 'irq-leaks', 'crit-over-1ms', 'umap-refused-bar2',
                     'umap-refused-foreign')
UAPI_THREAD_RECORD_BUDGET = 64   # lkpi-thread-records growth allowed per test process (ANV's worker threads)
# leak_rule accounts for allocations retained after a test in two groups.
# - per process, LinuxKPI's mm_struct (uma 'lkpimm', linux_current.c), and per distinct calling thread its
#   task_struct (uma 'lkpicurr'); both stay with the never-freed thread/proc records (E-D2-THREC). The thread count
#   is only partly observable: lkpi-thread-records counts linked records, and a stale record unlinked on thread_t
#   reuse (nmx_kernel.c nmx_thread_unlink_stale) leaves the counter while its task_struct stays allocated.
# - per migrate job (each user BO's CCS clear on Xe2), one drm_suballoc (64 B kmalloc, drm_suballoc.c:330) in the
#   USM batch pool holding the job's finished fence (drm_sched_fence + its xe_hw_fence, 384 B uma). They are freed only
#   when the suballocator wraps (drm_suballoc_try_free), so they rise by one entry per BO and drop in bulk.
#   Stats v2 counts both (suballocs, suballoc-fences; fork edit E-D2-CNT-SA) and sa_counted checks the bytes exactly;
#   a v1 record (an older kit) falls back to sa_model, which infers the entries from jobs-submitted with the
#   tolerances below.
UAPI_MM_RECORD_UMA = 80          # Bytes per process for mm_struct in the UMA accounting model.
UAPI_TASK_RECORD_UMA = 168       # Bytes per thread for task_struct, including unlinked records.
UAPI_SA_ENTRY = {'lkpikmalloc': 64, 'uma': 384}
# xe_gt.c usm.bb_pool SZ_512K on iGPU minus xe_sa.c's 4 KiB, over the smallest entry (bb_prefetch 1 KiB plus three
# dwords, 16-byte aligned): no more entries than this can be waiting for the wrap at any time.
UAPI_SA_RING_ENTRIES = (512 * 1024 - 4096) // 1040
# The migrate and queue fence slots can each retain one fence past a ring
# wrap and release it in a later round.
UAPI_SA_FENCE_SLACK = 2
# jobs-submitted includes both CCS clears and exec jobs. A clear's suballocation
# can appear one round after submission, so the v1 model carries a bounded number
# of unmatched jobs into the next round. A ring wrap clears the carry.
UAPI_SA_JOB_CARRY = 4
# A fence deficit reduces the UMA total. The range from -SHORT to +SLACK has
# seven values. Since 384 and 168 bytes have a common divisor of 24, the seven
# fence offsets give distinct remainders modulo the 168-byte task record.
UAPI_SA_FENCE_SHORT = 4
UAPI_QUIET_TRIES = 6             # after a test: re-read the counters 1 s apart until they settle (uapi_settled)
# Match RUN_BUDGET_MS in xetool/bsxe_xe.c. The Metal probe gets SIGTERM at
# this deadline and SIGKILL two seconds later if still running.
UAPI_RUN_BUDGET_S = 60
UAPI_KIT_BASE = '$HOME/bigsurf-xe'
PROBE_APP = 'BigSurfXeProbe.app'
PROBE_BUNDLE_ID = 'org.bigsurf.BigSurfXeProbe'
# The sandboxed probe needs an explicit exception for the BigSurf DRM user client.
PROBE_ENTITLEMENTS = {'com.apple.security.app-sandbox': True,
                      'com.apple.security.temporary-exception.iokit-user-client-class': ['IOAccelBigSurfXeDRMClient']}
XE_COMMANDS = ('query', 'store', 'store-all', 'timeout', 'pressure', 'refusals')
VK_TESTS = ('info', 'coh', 'big', 'render', 'all')
SAFE_ARG_RE = re.compile(r'[A-Za-z0-9_.,:+=-]{1,64}\Z')
SUITE_ARG_RE = re.compile(r'[A-Za-z0-9_.,:@+=-]{1,96}\Z')
RUN_FILES = ('stdout', 'stderr', 'exit', 'killed', 'log-stream.ndjson', 'log-stream.err', 'container',
             'entitlements.xml', 'entitlements.err', 'pid', 'codesign.out', 'codesign.err', 'codesign.exit',
             'deqp.qpa', 'deqp.exit')
UAPI_LIMITATIONS = [
    'D1 window runs compare with the remote --uapi open baseline (PLAN 2.1). Everyday IGT and CTS runs '
    'take the desktop baseline before round 1.',
    'The leak rule compares kernel counters (BigSurfXeUapi / debug.bigsurfxe_uapi_stats); it cannot see a leak the '
    'counters do not count. lkpi-thread-records growth is bounded by a fixed per-process budget, not by the exact '
    'thread count of the test.',
    'Pool and malloc steadiness (PLAN 8.3) is judged only with --rounds >= 3. lkpikmalloc and uma are judged '
    'against the records and the suballoc/suballoc-fences counters (UAPI_SA_ENTRY, sa_counted; a v1 record from an '
    'older kit falls back to the job-count inference of sa_model); a growth made only of 168-byte uma items is '
    'indistinguishable from task_structs of threads the counters do not show, and a suballocation kept with its fence '
    'is caught only by the one-ring bound.',
    'Sandbox proof is the wrapper\'s own sandbox_check, its container HOME, the container directory and the signed '
    'entitlements on the Surface; the App Sandbox profile itself is the OS\'s (S1, A-K3-7).',
]


def uapi_stats_view(raw):
    """debug.bigsurfxe_uapi_stats bytes -> parse_uapi_stats dict, or (None, why)."""
    if raw is None:
        return None, 'debug.bigsurfxe_uapi_stats absent'
    try:
        return parse_uapi_stats(raw), None
    except FormatError as error:
        return None, str(error)


def stats_delta(before, after, key):
    return after[key] - before[key]


def uapi_live_counters():
    """The *-live counters leak_rule rule (2) holds at their window-open values (the pools are judged separately)."""
    return [k for k in UAPI_COUNTERS if k.endswith('-live') and k not in UAPI_POOL_COUNTERS]


def uapi_settled(stats, window, discovery=False):
    """True once the gate is quiet and every live counter is back at its window-open value. xe tears a closed
    file's VMs and exec queues down asynchronously (b14 HW2: bo-live, vm-live and execq-live above the window right
    after the process exited), so a test's 'after' counters are re-read until this holds or the tries run out."""
    quiet = stats['inflight'] == 0 if discovery else not any(stats[k] for k in UAPI_QUIET_COUNTERS)
    return quiet and (window is None or all(stats[k] == window[k] for k in uapi_live_counters()))


def uapi_malloc_settled(previous, stats):
    """True when two consecutive reads show the same malloc-inuse: the RCU cleaner (linux_rcu.c, a taskqueue), xe's
    asynchronous VM/exec-queue teardown and drm_sched's free_job work release memory shortly after the process exits,
    so the harness waits (bounded by UAPI_QUIET_TRIES) for them before judging."""
    return previous is not None and stats is not None and previous['malloc-inuse'] == stats['malloc-inuse']


def sa_model(before, after, thread_budget=UAPI_THREAD_RECORD_BUDGET, carry=0):
    """Splits a round's lkpikmalloc/uma growth into the by-design parts. Returns (entries, slack, unexplained):
    entries = drm_suballoc entries kept (negative after a wrap), slack = fences kept beyond or short of them (each
    UAPI_SA_ENTRY['uma'] B, small and transient), unexplained = a reason string or None. carry = jobs of earlier
    rounds that have not shown their suballocation yet (UAPI_SA_JOB_CARRY)."""
    dk = after['malloc-inuse'].get('lkpikmalloc', 0) - before['malloc-inuse'].get('lkpikmalloc', 0)
    du = after['malloc-inuse'].get('uma', 0) - before['malloc-inuse'].get('uma', 0)
    unit_k, unit_u = UAPI_SA_ENTRY['lkpikmalloc'], UAPI_SA_ENTRY['uma']
    if dk % unit_k:
        return None, None, f'lkpikmalloc {dk:+d} is not whole {unit_k}-byte suballocations'
    entries = dk // unit_k
    jobs = stats_delta(before, after, 'jobs-submitted') + carry
    if entries > jobs:
        return entries, None, f'lkpikmalloc {dk:+d} = {entries} suballocations for {jobs} job(s)' + \
            (f' (incl. {carry} carried from earlier rounds)' if carry else '')
    if entries < -UAPI_SA_RING_ENTRIES:
        return entries, None, f'lkpikmalloc {dk:+d} frees more than the {UAPI_SA_RING_ENTRIES}-entry ring holds'
    procs = max(stats_delta(before, after, 'lkpi-proc-records'), 0)
    threads = max(stats_delta(before, after, 'lkpi-thread-records'), 0)
    hidden_max = thread_budget * max(procs, 1)
    rest = du - UAPI_MM_RECORD_UMA * procs - UAPI_TASK_RECORD_UMA * threads - unit_u * entries
    # rest = unit_u * slack + UAPI_TASK_RECORD_UMA * hidden, hidden >= 0 the task_structs of unlinked records;
    # 384 and 168 have gcd 24 and |slack| <= 2, so a slack and hidden count fit a rest in at most one way
    for slack in range(-UAPI_SA_FENCE_SHORT, UAPI_SA_FENCE_SLACK + 1):
        hidden, odd = divmod(rest - unit_u * slack, UAPI_TASK_RECORD_UMA)
        if not odd and 0 <= hidden <= hidden_max:
            return entries, slack, None
    return entries, None, (f'uma {du:+d} is not {procs} mm + >= {threads} task record(s) + {entries} fence(s) of '
                           f'{unit_u} B (residue {rest:+d})')


def sa_counted(before, after, thread_budget=UAPI_THREAD_RECORD_BUDGET):
    """Stats v2: a round's lkpikmalloc/uma growth against the suballocs and suballoc-fences counters (E-D2-CNT-SA),
    exactly: lkpikmalloc = UAPI_SA_ENTRY['lkpikmalloc'] x the suballocs delta, uma = the records (an mm per new
    process, a task_struct per new or unlinked thread record) + UAPI_SA_ENTRY['uma'] x the suballoc-fences delta.
    Returns (entries, fences, unexplained): the two deltas and a reason string or None."""
    dk = after['malloc-inuse'].get('lkpikmalloc', 0) - before['malloc-inuse'].get('lkpikmalloc', 0)
    du = after['malloc-inuse'].get('uma', 0) - before['malloc-inuse'].get('uma', 0)
    unit_k, unit_u = UAPI_SA_ENTRY['lkpikmalloc'], UAPI_SA_ENTRY['uma']
    entries, fences = stats_delta(before, after, 'suballocs'), stats_delta(before, after, 'suballoc-fences')
    if dk != unit_k * entries:
        return entries, fences, (f'lkpikmalloc {dk:+d} is not {entries:+d} suballocation(s) x {unit_k} B '
                                 f'(residue {dk - unit_k * entries:+d})')
    procs = max(stats_delta(before, after, 'lkpi-proc-records'), 0)
    threads = max(stats_delta(before, after, 'lkpi-thread-records'), 0)
    rest = du - UAPI_MM_RECORD_UMA * procs - UAPI_TASK_RECORD_UMA * threads - unit_u * fences
    # what is left must be task_structs of thread records the counter unlinked (nmx_thread_unlink_stale), as in
    # sa_model: none for a query, at most thread_budget per process
    hidden, odd = divmod(rest, UAPI_TASK_RECORD_UMA)
    if odd or not 0 <= hidden <= thread_budget * max(procs, 1):
        return entries, fences, (f'uma {du:+d} is not {procs} mm + >= {threads} task record(s) + {fences:+d} '
                                 f'suballocation fence(s) of {unit_u} B (residue {rest:+d})')
    return entries, fences, None


def tool_leak_settled(test, status, records, after, window):
    """bsxe-xe's own leak verdict compares counters it read while its node was still open, before xe's asynchronous
    teardown (b14 HW2 round 2: bo-live 23, vm-live 2, execq-live 3 in the tool's stats_after, window values in the
    harness's re-read). When that is the run's only failure (the tool keeps its first failure, so failed_op 'leak'
    means everything else passed) and the harness's settled counters are at the window-open values, the round
    passes on leak_rule's verdict; the tool's reason stays in the row. Returns the new reason, or None."""
    if test != 'xe' or status != 'fail' or len(records) != 1 or after is None or window is None:
        return None
    record = records[0]
    if record.get('result') != 'wrong-data' or record.get('failed_op') != 'leak' or record.get('exit') != 5:
        return None
    if not uapi_settled(after, window):
        return None
    return (f'exit 5, the tool\'s in-process leak check ({record.get("reason")}) read its counters before xe\'s '
            f'asynchronous teardown; the harness\'s re-read after the run is at the window-open values')


def leak_rule(window, rounds, processes=None, thread_budget=UAPI_THREAD_RECORD_BUDGET, discovery=False):
    """PLAN 8.3 over parsed counter records (parse_uapi_stats / parse_uapi shape).

    window: the counters right after the window opened (A-K2-7: live counters include the kernel's own objects, so
    every comparison is a window delta, never an absolute zero). rounds: [{'before', 'after'}] for each test run, the
    'after' taken once the gate was quiet. processes: test processes run (None skips the record bound).

    Rules: (1) after each round the gate is quiet (UAPI_QUIET_COUNTERS 0); (2) every *-live counter except the pools
    equals its window-open value; (3) with >= 3 rounds, ttm-pages-live, page-pool-live and every malloc-inuse type are
    identical after rounds 2..R (round 1 may fill caches, A-T1-5), except lkpikmalloc and uma, whose growth in each of
    rounds 2..R must be the records and drm_suballoc entries of sa_counted (stats v2; a v1 record falls back to the
    inference of sa_model, with a note), and lkpikmalloc stays within one ring above the window; (4)
    lkpi-proc-records grows by at most
    `processes` and lkpi-thread-records by at most processes x thread_budget over this run (from its first
    'before'); (5) no round grows a
    UAPI_FATAL_DELTAS counter and gt-resets is 0; (6) every job a round submitted is done (jobs-done delta =
    jobs-submitted delta). Returns {'status': pass|fail|missing, 'problems', 'notes', 'rounds', 'crit'}."""
    out = {'status': 'pass', 'problems': [], 'notes': [], 'rounds': [], 'crit': {}}
    if window is None or not rounds or any(r.get('before') is None or r.get('after') is None for r in rounds):
        out['status'] = 'missing'
        out['problems'].append('a counter record is missing (window, before or after)')
        return out
    live = uapi_live_counters()
    for i, r in enumerate(rounds, 1):
        before, after = r['before'], r['after']
        entry = {'round': i, 'deltas': {k: stats_delta(before, after, k) for k in UAPI_COUNTERS
                                        if k in before and k in after and stats_delta(before, after, k)}}
        out['rounds'].append(entry)
        loud = [k for k in (('inflight',) if discovery else UAPI_QUIET_COUNTERS) if after[k]]
        if discovery:
            for key in uapi_live_counters():
                if before[key] != window[key]:
                    out['problems'].append(f'round {i}: before {key} {before[key]} != window-open {window[key]}')
            if before['inflight']:
                out['problems'].append(f'round {i}: before inflight {before["inflight"]} != 0')
        if loud:
            out['problems'].append(f'round {i}: gate not quiet after the test ({", ".join(f"{k}={after[k]}" for k in loud)})')
        for key in live:
            if after[key] != window[key]:
                out['problems'].append(f'round {i}: {key} {after[key]} != window-open {window[key]}')
        for key in UAPI_FATAL_DELTAS:
            if after[key] > before[key]:
                out['problems'].append(f'round {i}: {key} grew by {after[key] - before[key]}')
        if after['gt-resets']:
            out['problems'].append(f'round {i}: gt-resets {after["gt-resets"]} (OD4: must stay 0)')
        done, submitted = stats_delta(before, after, 'jobs-done'), stats_delta(before, after, 'jobs-submitted')
        if done != submitted:
            out['problems'].append(f'round {i}: jobs-done +{done} but jobs-submitted +{submitted}')
    if len(rounds) >= 3:
        later = [r['after'] for r in rounds[1:]]
        for key in UAPI_POOL_COUNTERS:
            values = [a[key] for a in later]
            if len(set(values)) != 1:
                out['problems'].append(f'{key} not steady after rounds 2..{len(rounds)}: {values}')
        names = sorted({n for a in later for n in a['malloc-inuse']} - set(UAPI_SA_ENTRY))
        for name in names:
            values = [a['malloc-inuse'].get(name, 0) for a in later]
            if len(set(values)) != 1:
                out['problems'].append(f'malloc-inuse {name} not steady after rounds 2..{len(rounds)}: {values}')
        counted = all(k in r[side] for r in rounds for side in ('before', 'after') for k in UAPI_SA_COUNTERS)
        if counted:
            # stats v2: the suballocations and their fences are counted, so the bytes must match them exactly
            for i, r in enumerate(rounds[1:], 2):
                entries, fences, why = sa_counted(r['before'], r['after'], thread_budget)
                if why:
                    out['problems'].append(f'round {i}: malloc-inuse {why}')
                else:
                    out['notes'].append(f'round {i}: {entries:+d} suballocation(s), {fences:+d} fence(s) held '
                                        f'(suballoc counters)')
        else:
            out['notes'].append('suballoc counters absent (stats v1, a kit before E-D2-CNT-SA): lkpikmalloc and uma '
                                'judged by the job-count inference with tolerances (UAPI_SA_JOB_CARRY, '
                                'UAPI_SA_FENCE_SHORT, UAPI_SA_FENCE_SLACK)')
        # v1: each round 2..R must be the records and suballocations of sa_model, and the fence slack must not add up
        # over the run (a fence kept per round is a leak, not a single-slot holder)
        slack_sum = slack_rounds = 0
        carry = 0
        for i, r in enumerate([] if counted else rounds, 1):
            entries, slack, why = sa_model(r['before'], r['after'], thread_budget, carry)
            jobs = stats_delta(r['before'], r['after'], 'jobs-submitted')
            carry = min(max(carry + jobs - max(entries or 0, 0), 0), UAPI_SA_JOB_CARRY)
            if i == 1:
                continue
            if why:
                out['problems'].append(f'round {i}: malloc-inuse {why}')
            elif slack > 0 and entries >= 0:
                # without a wrap every kept fence has its suballocation; a single-slot holder can keep one past
                # its suballocation only when the wrap frees that suballocation, and releases it later (slack < 0)
                out['problems'].append(f'round {i}: malloc-inuse uma keeps {slack} fence(s) of '
                                       f'{UAPI_SA_ENTRY["uma"]} B beyond its suballocations without a ring wrap')
            else:
                slack_sum += slack
                slack_rounds += bool(slack)
                out['notes'].append(f'round {i}: {entries:+d} suballocation(s) waiting for the ring wrap'
                                    + (f', fence slack {slack:+d}' if slack else ''))
        # the holders give back what a wrap left them on their next job, once; slack in more than one round, or more
        # than the holders can keep, is a fence or kmalloc kept or lost every round
        if slack_rounds > 1 or slack_sum > UAPI_SA_FENCE_SLACK or slack_sum < -UAPI_SA_FENCE_SHORT:
            out['problems'].append(f'malloc-inuse uma: fence slack {slack_sum:+d} in {slack_rounds} of rounds '
                                   f'2..{len(rounds)} (single-slot holders explain at most {UAPI_SA_FENCE_SLACK} '
                                   f'kept and {UAPI_SA_FENCE_SHORT} short, once)')
    else:
        out['notes'].append(f'pools and malloc-inuse not judged ({len(rounds)} round(s); PLAN 8.3 needs >= 3)')
    last, first = rounds[-1]['after'], rounds[0]['before']
    # the ring bounds what the window can hold: lkpikmalloc above the window beyond a full ring is a leak, however
    # slowly it grew (it would otherwise hide in the sawtooth of wraps)
    ring_bytes = UAPI_SA_RING_ENTRIES * UAPI_SA_ENTRY['lkpikmalloc']
    above = max(r['after']['malloc-inuse'].get('lkpikmalloc', 0) for r in rounds) - \
        window['malloc-inuse'].get('lkpikmalloc', 0)
    if above > ring_bytes:
        out['problems'].append(f'malloc-inuse lkpikmalloc {above:+d} above the window-open value, more than a full '
                               f'suballocation ring ({UAPI_SA_RING_ENTRIES} x {UAPI_SA_ENTRY["lkpikmalloc"]} B)')
    if processes is None:
        out['notes'].append('thread/proc record growth not judged (process count unknown)')
    else:
        # Count from the first sample of this run. Earlier runs in the same window
        # retain their own process and thread records (E-D2-THREC).
        proc, thread = last['lkpi-proc-records'] - first['lkpi-proc-records'], \
            last['lkpi-thread-records'] - first['lkpi-thread-records']
        if proc > processes:
            out['problems'].append(f'lkpi-proc-records +{proc} for {processes} process(es)')
        if thread > processes * thread_budget:
            out['problems'].append(f'lkpi-thread-records +{thread} over {processes} x {thread_budget}')
    out['crit'] = {'crit-over-1ms': last['crit-over-1ms'] - first['crit-over-1ms'],
                   'crit-max-us-before': first['crit-max-us'], 'crit-max-us-after': last['crit-max-us'],
                   # crit-max-us spans the shim lifetime. Only an increase identifies this window's maximum.
                   'crit-max-us-window': last['crit-max-us'] if last['crit-max-us'] > first['crit-max-us'] else None}
    if out['problems']:
        out['status'] = 'fail'
    return out


def window_crit(before, after):
    """crit-* over one interval (A-K0-1: counts from shim start; the window's share is the delta)."""
    if before is None or after is None:
        return 'missing', 'counter record missing', None
    over = after['crit-over-1ms'] - before['crit-over-1ms']
    detail = {'crit-over-1ms': over, 'crit-max-us-before': before['crit-max-us'],
              'crit-max-us-after': after['crit-max-us'],
              'crit-max-us-window': after['crit-max-us'] if after['crit-max-us'] > before['crit-max-us'] else None}
    return ('fail' if over else 'pass'), f'crit-over-1ms +{over}, crit-max-us {before["crit-max-us"]} -> ' \
                                        f'{after["crit-max-us"]}', detail


def parse_dri_nodes(text):
    return sorted(n for n in text.split() if n)


def accel_view(run, label):
    result = run.query('accel')
    run.save(f'{label}/accel.plist', result.stdout or b'')
    try:
        return parse_accel(result.stdout or b''), None
    except FormatError as error:
        return None, str(error)


def read_stats(run, label):
    raw = run.tool['read_uapi_stats'](run.t)
    run.save(f'{label}/uapi-stats.bin', raw or b'')
    stats, why = uapi_stats_view(raw)
    run.save(f'{label}/uapi-stats.json', {'stats': stats, 'error': why})
    return stats, why


def load_window(path):
    """The window record a `remote --uapi open` run wrote (its evidence directory or window.json)."""
    path = Path(path)
    path = path / 'window.json' if path.is_dir() else path
    if not path.is_file():
        raise SystemExit(f'no window record at {path} (pass the remote --uapi open evidence directory)')
    record = json.loads(path.read_text())
    if record.get('schema') != 1 or record.get('stats_open') is None:
        raise SystemExit(f'{path}: not a usable window record (the open did not record counters)')
    return record


def d2_prechecks(run, checks, window=None):
    """RUN-D1-STAGE5-PASSED, RUN-KIT-PROFILE-D2 (PLAN 5.9) and, with a window record, RUN-WINDOW-SAME-BOOT."""
    view, before = run.before.get('view'), run.before
    results = before.get('results')

    def add(check, ok, value, details):
        checks.append({'check': check, 'pass': bool(ok), 'value': value, 'details': details})
    s5 = (view or {}).get('stages', {}).get(5) if view else None
    add('RUN-D1-STAGE5-PASSED', bool(view) and view['stage'] >= 5 and results is not None and results[5] == 1
        and s5 is not None and s5['result'] == 1,
        {'highest': view['stage'] if view else None, 'results5': results[5] if results else None,
         'S5': s5['result'] if s5 else None}, 'D1 stage 5 passed in this boot (PLAN 7.2)')
    uapi_oid = (before.get('sysctl') or {}).get('uapi')
    add('RUN-KIT-PROFILE-D2', results is not None and len(results) == 9 and uapi_oid is not None,
        {'results': len(results) if results else None, 'debug.bigsurfxe_uapi': uapi_oid},
        'a d2 kit: int32[9] results and debug.bigsurfxe_uapi (A-K1-1)')
    if window is not None:
        boot = run.boot['boottime'] if run.boot else None
        add('RUN-WINDOW-SAME-BOOT', boot is not None and boot == window.get('boottime'),
            {'boot': boot, 'window': window.get('boottime')}, 'the window record is from this boot')


# Admission rows --force-precheck cannot override: a D2 step the state machine or the window rules refuse never runs.
D2_ADMISSION_CHECKS = frozenset(('RUN-SERVICE', 'RUN-STATE', 'RUN-D1-STAGE5-PASSED', 'RUN-KIT-PROFILE-D2',
                                 'RUN-WINDOW-SAME-BOOT', 'RUN-WINDOW-OPEN', 'RUN-USERLAND'))


def precheck_rows(run, args, checks, rows, title='PLAN.md 6.2 run conditions and the D2 admission',
                  admission=D2_ADMISSION_CHECKS):
    """RUN-PRECHECKS; True when the step must not run. A failed check is forced only when --force-precheck names
    it and it is neither unforceable() nor an admission row; any failed check left unforced refuses the step."""
    names = set(getattr(args, 'force_precheck', None) or ())
    failed = [c for c in checks if not c['pass']]
    hard = [c['check'] for c in failed if unforceable(c['check']) or c['check'] in admission]
    for check in failed:
        check['forced'] = check['check'] in names and check['check'] not in hard
    unnamed = [c['check'] for c in failed if not c['forced'] and c['check'] not in hard]
    refused = any(not c['forced'] for c in failed)
    run.save('prechecks.json', checks)
    status = 'pass' if not failed else ('fail' if refused else 'forced')
    rows.append(('RUN-PRECHECKS', status, f'{len(checks) - len(failed)}/{len(checks)} passed'
                 + (f'; failed: {", ".join(c["check"] for c in failed)}' if failed else '')
                 + (f'; forced: {", ".join(c["check"] for c in failed if c["forced"])}' if names and failed else '')
                 + (f'; not overridable: {", ".join(hard)}' if hard and names else '')
                 + (f'; not named: {", ".join(unnamed)}' if unnamed and names else '')))
    run.record('prechecks', title, status, evidence='prechecks.json')
    return refused


def remote_uapi(root, args, transport=None, tool=None, sleep=time.sleep, clock=time.monotonic):
    """`remote --uapi open|close`: one U window transition with the D1 prechecks; 0 pass, 1 not pass, 3 refused."""
    if args.output.exists():
        raise SystemExit(f'output must not exist: {args.output}')
    close = args.uapi == 'close'
    window = load_window(args.window) if close else None
    if not close and getattr(args, 'window', None):
        raise SystemExit('--window is the open run\'s record; it belongs to --uapi close and uapi')
    output = args.output.resolve()
    output.mkdir(parents=True)
    args.stage = f'uapi-{args.uapi}'
    if tool is None:
        tool = runpy.run_path(str(root / 'tools/stage-xe.py'))
    if transport is None:
        transport = tool['make_transport'](args.host, args.access)
    run = Remote(root, output, args, transport, tool, sleep, clock)
    started = clock()
    rows, leak = [], None
    if getattr(args, 'wait_uptime', 0):
        run.wait_uptime(args.wait_uptime)
    checks = run.prechecks(STAGE_U, close=close)
    d2_prechecks(run, checks, window)
    if precheck_rows(run, args, checks, rows):
        return finish(run, args, STAGE_U, rows, checks, None, None, None, None, started, refused=True)
    stats_before, why_before = read_stats(run, 'before')
    nodes_before = parse_dri_nodes((run.query('dri-nodes').stdout or b'').decode(errors='replace'))
    accel_before, accel_before_error = accel_view(run, 'before')
    request = tool['sysctl_write'](run.t, 'uapi', 0 if close else 1, args.sudo)
    run.save('request.json', request)
    rows.append(('UAPI-REQUEST', 'pass' if request['ok'] else 'fail',
                 request['command'] if request['ok'] else f'exit {request["exit"]}: {request["stderr"]}'))
    run.record('request', f'debug.bigsurfxe_uapi={0 if close else 1}', 'pass' if request['ok'] else 'fail',
               evidence='request.json')
    polls = settle = None
    if request['ok']:
        polls, settle = run.poll(STAGE_U, STAGE_WDOG_S[STAGE_U], close=close)
        bad = settle in ('timeout', 'service-absent', 'bad-state')
        rows.append(('UAPI-COMPLETE', 'fail' if bad else 'pass', f'{settle} after {len(polls)} poll(s)'))
        run.record('poll', f'poll until the window {"closed" if close else "opened"}', 'fail' if bad else 'pass',
                   evidence='poll.jsonl')
    after = run.snapshot('after')
    stats_after, why_after = read_stats(run, 'after')
    nodes_after = parse_dri_nodes((run.query('dri-nodes').stdout or b'').decode(errors='replace'))
    accel_after, accel_after_error = accel_view(run, 'after')
    logs = run.logs()
    run.record('capture', 'registry, sysctls, counters, accelerator, nodes and logs after the transition', 'pass',
               evidence='after/')
    liveness = capture_liveness(run)
    run.save('liveness.json', liveness)
    view = after['view']
    events, _, _ = merge_events(logs)
    refusals, refusal_problems = uapi_refusals(events)
    state = view['state']['kind'] if view else None
    u = (view or {}).get('stages', {}).get(STAGE_U) if view else None
    if close:
        rows.append(('UAPI-STATE', 'pass' if state == 'armed-idle' else 'fail', f'state {state} after the close'))
        rows.append(('UAPI-NODES', 'fail' if nodes_after else 'pass',
                     f'/dev/dri after the close: {" ".join(nodes_after) or "absent"}'))
        rows.append(('UAPI-ACCEL', 'pass' if accel_after is not None and not accel_after['present'] else 'fail',
                     accel_after_error or ('BigSurfXeAccel gone' if not accel_after['present']
                                           else 'BigSurfXeAccel still in the registry')))
        quiet = stats_after is not None and not any(stats_after[k] for k in UAPI_QUIET_COUNTERS)
        rows.append(('UAPI-QUIET', 'pass' if quiet else ('missing' if stats_after is None else 'fail'),
                     why_after or ', '.join(f'{k}={stats_after[k]}' for k in UAPI_QUIET_COUNTERS)))
        # Compare live counters before teardown with their open baseline. Include
        # the open and close operations themselves when checking critical sections and fatal events.
        leak = leak_rule(window['stats_open'], [{'before': window['stats_open'], 'after': stats_before}])
        rows.append(('UAPI-LEAK', leak['status'], '; '.join(leak['problems']) or 'live counters at window-open values'))
        status, reason, crit = window_crit(window.get('stats_before_open'), stats_after)
        rows.append(('UAPI-CRIT', status, reason))
        fatal = [k for k in UAPI_FATAL_DELTAS if stats_after and window.get('stats_before_open')
                 and stats_after[k] > window['stats_before_open'][k]]
        rows.append(('UAPI-FATAL', 'missing' if stats_after is None else ('fail' if fatal else 'pass'),
                     ', '.join(fatal) or 'no timeout, wedge, reset or IRQ leak over the window'))
        cfg_open, cfg_now = window.get('cfg_reads_open'), ((run.before.get('view') or {}).get('cfg') or {}).get('reads')
        rows.append(('UAPI-CFG-READS', 'missing' if cfg_open is None or cfg_now is None else
                     ('pass' if cfg_now == cfg_open else 'fail'),
                     f'BigSurfXeCfg reads {cfg_open} at open, {cfg_now} before the close (PLAN 7.2 HW1: 0 during '
                     'the window)'))
    else:
        rows.append(('UAPI-STATE', 'pass' if state == 'open' else 'fail', f'state {state} after the open'))
        want = {'card0', 'renderD128'}
        rows.append(('UAPI-NODES', 'pass' if want <= set(nodes_after) and not nodes_before else 'fail',
                     f'/dev/dri before: {" ".join(nodes_before) or "absent"}; after: {" ".join(nodes_after) or "absent"}'))
        accel_flag = u is not None and u.get('accel') != 1
        if accel_after is None:
            rows.append(('UAPI-ACCEL', 'fail', accel_after_error))
        elif accel_after['present'] == (not accel_flag) and not accel_after['clients']:
            rows.append(('UAPI-ACCEL', 'pass', 'BigSurfXeAccel registered, no client' if accel_after['present']
                         else f'no BigSurfXeAccel (BigSurfXeU.accel={u.get("accel") if u else None}: uapi-no-accel)'))
        else:
            rows.append(('UAPI-ACCEL', 'fail', f'registry present={accel_after["present"]}, clients '
                         f'{len(accel_after["clients"])}, BigSurfXeU.accel={u.get("accel") if u else None}'))
        status, reason, crit = window_crit(stats_before, stats_after)
        rows.append(('UAPI-CRIT', status, reason))
        rows.append(('UAPI-STATS', 'pass' if stats_after is not None else 'fail',
                     why_after or f'debug.bigsurfxe_uapi_stats v{stats_after["version"]} readable'))
    rows.append(('UAPI-REFUSAL-LOG', 'fail' if refusal_problems else 'pass',
                 '; '.join(p['problem'] for p in refusal_problems) or f'{len(refusals)} logged refusal(s)'))
    if not close and view is not None:
        cfg = view.get('cfg') or {}
        run.save('window.json', {'schema': 1, 'boottime': run.boot['boottime'] if run.boot else None,
                                 'opened': state == 'open', 'stats_before_open': stats_before,
                                 'stats_open': stats_after, 'cfg_reads_open': cfg.get('reads'),
                                 'results': after.get('results'), 'u': u, 'accel': accel_after,
                                 'nodes': nodes_after})
    extra = {'uapi': {'action': args.uapi, 'window': str(args.window) if close else None,
                      'stats_before': stats_before, 'stats_after': stats_after,
                      'stats_errors': [w for w in (why_before, why_after) if w],
                      'nodes_before': nodes_before, 'nodes_after': nodes_after,
                      'accel_before': accel_before, 'accel_after': accel_after,
                      'accel_errors': [w for w in (accel_before_error, accel_after_error) if w],
                      'refusals': refusals, 'refusal_problems': refusal_problems, 'crit': crit,
                      'leak': leak},
             'limitations_d2': UAPI_LIMITATIONS}
    return finish(run, args, STAGE_U, rows, checks, request, polls, after, logs, started, liveness=liveness,
                  settle=settle, extra=extra)


# ---- uapi: one test inside the open window --------------------------------------------------------------------------

METAL_READER = '/System/Library/PrivateFrameworks/GPUCompiler.framework/Versions/32023/Libraries/libLLVM.dylib'
METAL_READER_UUID = '3ec4a414feef30b48b34002e920cfee8'
METAL_COMPUTE_SHA = '6baa50de313d45f921767472ceace6cbd2c42eeb21fed0dc9df522f105690c42'
METAL_RENDER_SHA = '4c61662778d0697b9b3978e256e9ae7511c24b5e2b538ecac49c9aa7f19243e2'


def metal_script(kit_id, run_id, sandboxed, route):
    if route not in ('direct', 'discovery') or not re.fullmatch(r'[A-Za-z0-9][A-Za-z0-9._-]{0,63}', kit_id) or not re.fullmatch(r'[A-Za-z0-9][A-Za-z0-9._-]{0,63}', run_id):
        raise ValueError('invalid Metal route, kit or run id')
    kit=f'"{UAPI_KIT_BASE}/{kit_id}"'
    stem='Discovery' if route=='discovery' else 'Probe'
    app=f'{kit}/BigSurfMetal{stem}' + ('Sandbox.app' if sandboxed else '.app')
    bundle='org.bigsurf.Metal'+stem+('Sandbox' if sandboxed else '')
    binary=f'{app}/Contents/MacOS/bsmtl-probe'
    plugin=f'{app}/Contents/Frameworks/BigSurfMTLDriver.bundle/Contents/MacOS/BigSurfMTLDriver'
    shader=f'{app}/Contents/Resources/probe.metallib'
    return '\n'.join([
        'umask 077', f'R="{UAPI_KIT_BASE}/runs/{run_id}"', 'mkdir -p "$(dirname "$R")" && mkdir "$R" && cd "$R" || exit 90',
        f"/usr/bin/log stream --style ndjson --predicate '{LOG_PREDICATE}' > log-stream.ndjson 2> log-stream.err &", 'L=$!',
        f'codesign --verify --strict --deep {app} > codesign.out 2> codesign.err; echo $? > codesign.exit',
        f'codesign -d --entitlements - --xml {app} > entitlements.xml 2> entitlements.err',
        f'if [ -d "$HOME/Library/Containers/{bundle}" ]; then echo present; else echo absent; fi > container',
        'if [ "$(cat codesign.exit)" = 0 ]; then',
        f'env -i HOME="$HOME" USER="$USER" PATH=/usr/bin:/bin:/usr/sbin:/sbin MESA_SHADER_CACHE_DISABLE=true {binary} {route} {plugin} {shader} > stdout 2> stderr &',
        'P=$!', 'echo $P > pid',
        f'( sleep {UAPI_RUN_BUDGET_S}; if kill -TERM $P 2>/dev/null; then echo killed > killed; sleep 2; kill -KILL $P 2>/dev/null || true; fi ) >/dev/null 2>&1 &', 'K=$!',
        'wait $P; echo $? > exit', 'kill $K 2>/dev/null; wait $K 2>/dev/null',
        'else echo 90 > exit; echo signature verification failed > stderr; fi',
        f'if [ -d "$HOME/Library/Containers/{bundle}" ]; then echo present; else echo absent; fi > container',
        'kill $L 2>/dev/null; wait $L 2>/dev/null', 'tar -cf - .'])+'\n'


def metal_accel_view(run, label):
    result=run.query('metal-accel')
    run.save(f'{label}/metal-accel.plist', result.stdout or b'')
    if result.returncode != 0: return None, f'ioreg exit {result.returncode}'
    if not (result.stdout or b'').strip(): return {'present':False, 'drm_clients':[], 'children':[]}, None
    try:
        root=plistlib.loads(result.stdout)
        props=select_service(root, 'BigSurfAccel')
        expected={'MetalPluginClassName':'BigSurfMTLDevice', 'MetalPluginName':'../../../Library/GPUBundles/BigSurfMTLDriver'}
        if any(props.get(k)!=v for k,v in expected.items()): raise FormatError('discovery metadata differs')
        children=[]
        def walk(node):
            for c in node.get('IORegistryEntryChildren', []) or []:
                if not isinstance(c,dict): raise FormatError('invalid BigSurfAccel child')
                children.append({'class':c.get('IOObjectClass'), 'creator':c.get('IOUserClientCreator')})
                walk(c)
        walk(props)
        return {'present':True, 'drm_clients':[c for c in children if c['class']=='IOAccelBigSurfDRMClient'], 'children':children}, None
    except (ValueError, TypeError, FormatError, plistlib.InvalidFileException) as e:
        return None, f'BigSurfAccel registry: {e}'


def metal_client_identities(view):
    return sorted((client['class'], client['creator'] or '') for client in view['drm_clients'])


def judge_metal(files, sandboxed, route):
    errors=[]; records=[]; info=[]; reader=[]; cache=[]; discovery=[]; images=[]
    try:
        records=[json.loads(x) for x in (files.get('stdout') or b'').decode().splitlines() if x.strip()]
        for line in (files.get('stderr') or b'').decode().splitlines():
            if line.startswith('bsmtl-cache: '):
                d=json.loads(line[len('bsmtl-cache: '):])
                if not isinstance(d,dict): raise ValueError('cache record is not an object')
                cache.append(d)
            elif line.startswith('{'):
                d=json.loads(line)
                if not isinstance(d,dict): raise ValueError('probe record is not an object')
                if 'bundle' in d: info.append(d)
                elif 'reader' in d: reader.append(d)
                elif 'discovery' in d: discovery.append(d)
                elif 'plugin_image' in d: images.append(d)
    except (UnicodeError, ValueError, TypeError) as e: errors.append(f'malformed probe evidence: {e}')
    code=(files.get('exit') or b'').strip()
    if code != b'0': errors.append(f'exit {code.decode(errors="replace") or "missing"}' + (' (discovery absent)' if route=='discovery' and code==b'14' else ''))
    if (files.get('killed') or b'').strip(): errors.append('probe timed out')
    want={'compute':'pass','render':'pass','compute_sha256':METAL_COMPUTE_SHA,'render_sha256':METAL_RENDER_SHA}
    if records != [want]: errors.append('GPU result or oracle hashes differ')
    bundle='org.bigsurf.Metal'+('Discovery' if route=='discovery' else 'Probe')+('Sandbox' if sandboxed else '')
    if route=='discovery':
        if (len(discovery)!=1 or discovery[0].get('discovery') is not True or discovery[0].get('enumerated') is not True or
            discovery[0].get('nvmtl_enable_present') is not False or type(discovery[0].get('registry_id')) is not int or
            discovery[0]['registry_id'] <= 0 or type(discovery[0].get('default_registry_id')) is not int or discovery[0]['default_registry_id'] <= 0):
            errors.append('normal Metal discovery evidence differs')
        if images != [{'plugin_image':'/Library/GPUBundles/BigSurfMTLDriver.bundle/Contents/MacOS/BigSurfMTLDriver'}]:
            errors.append('system plugin image differs')
    if len(info)!=1 or info[0].get('bundle')!=bundle or type(info[0].get('sandboxed')) is not bool or info[0]['sandboxed'] != sandboxed:
        errors.append('process bundle/sandbox evidence differs')
    elif sandboxed and (not isinstance(info[0].get('home'),str) or not info[0]['home'].endswith('/Library/Containers/'+bundle+'/Data') or (files.get('container') or b'').strip()!=b'present'):
        errors.append('sandbox container evidence differs')
    try: ent=plistlib.loads(files.get('entitlements.xml') or b'')
    except Exception: ent=None
    expected={} if route=='discovery' else {'com.apple.security.cs.disable-library-validation':True}
    if sandboxed: expected['com.apple.security.app-sandbox']=True
    if ent!=expected or not isinstance(ent,dict) or any(type(v) is not bool for v in ent.values()) or (files.get('codesign.exit') or b'').strip()!=b'0': errors.append('signature or entitlements differ')
    if len(reader)!=1 or reader[0].get('reader')!=METAL_READER or reader[0].get('uuid')!=METAL_READER_UUID or type(reader[0].get('symbols')) is not int or reader[0]['symbols']!=10:
        errors.append('target AIR reader identity differs')
    def safe_cache(path, suffix):
        base = r'/(?:private/)?(?:var/folders/[^/]+/[^/]+/T|tmp)'
        if sandboxed:
            home = info[0].get('home') if len(info) == 1 and isinstance(info[0], dict) else None
            if (not isinstance(home, str) or not home.startswith('/') or home != posixpath.normpath(home) or
                    not home.endswith('/Library/Containers/' + bundle + '/Data')):
                return False
            base = re.escape(home + '/tmp')
        return (isinstance(path,str) and path == posixpath.normpath(path) and
                re.fullmatch(base + r'/bsmtl-probe-[A-Za-z0-9]{6}/' + suffix, path) is not None)
    if len(cache)!=2 or cache[0].get('stage')!='initial' or cache[1].get('stage')!='completed': errors.append('cache records missing or duplicated')
    else:
        first,last=cache
        if (not safe_cache(first.get('air_cache'),'aircache') or not safe_cache(first.get('spv_cache'),'spvcache') or
            first['air_cache'].rsplit('/',1)[0]!=first['spv_cache'].rsplit('/',1)[0] or
            first['air_cache']!=last.get('air_cache') or first['spv_cache']!=last.get('spv_cache') or
            type(first.get('entries')) is not int or first['entries']!=0 or type(first.get('spv_entries')) is not int or first['spv_entries']!=0 or
            type(last.get('air_text_files')) is not int or last['air_text_files']<1 or
            first.get('mesa_shader_cache_disable')!='true' or last.get('mesa_shader_cache_disable')!='true'):
            errors.append('fresh cache/reader-use evidence differs')
    evidence={'identity':info,'reader':reader,'cache':cache,'discovery':discovery,'images':images}
    return ('fail' if errors else 'pass'), '; '.join(errors) or 'Metal compute and render match CPU oracles', records, evidence


def test_argv(test, argv, sandboxed, kill_after):
    """Validated tool arguments (no shell syntax; the D2 tools' own ranges stay theirs). Raises SystemExit."""
    argv = list(argv)
    if argv[:1] == ['--']:
        argv = argv[1:]
    arg_re = SUITE_ARG_RE if test in ('igt', 'vk-cts') else SAFE_ARG_RE
    bad = [a for a in argv if not arg_re.match(a)]
    if bad:
        raise SystemExit(f'unsafe tool argument(s): {bad}')
    if test == 'metal':
        if argv or kill_after:
            raise SystemExit('metal takes no tool arguments or --kill-after')
    elif test == 'headless':
        if argv or not sandboxed or kill_after:
            raise SystemExit('headless requires --sandboxed and no arguments or --kill-after')
    elif test == 'igt':
        if any(a in ('--list', '--igt-dir', '--testlist', '--probe-exec') for a in argv):
            raise SystemExit('--list, --igt-dir, --testlist and --probe-exec are not for hardware runs')
        if kill_after:
            raise SystemExit('--kill-after is only supported for --test vk')
    elif test == 'vk-cts':
        if any(a in ('--compile-only', '--spirv-only', '--shaders', '--vk-lib') for a in argv):
            raise SystemExit('--compile-only, --spirv-only, --shaders and --vk-lib are not for hardware runs')
        if kill_after:
            raise SystemExit('--kill-after is only supported for --test vk')
    elif test == 'xe':
        command = [a for a in argv if not a.startswith('--')][:1]
        if not command or command[0] not in XE_COMMANDS:
            raise SystemExit(f'bsxe-xe needs a command from {", ".join(XE_COMMANDS)}')
        if any(a in ('--fake', '--mutate', '--device') for a in argv):
            raise SystemExit('--fake, --mutate and --device are not for hardware runs')
        if sandboxed and '--iokit' not in argv:
            raise SystemExit('a sandboxed bsxe-xe needs --iokit (App Sandbox denies /dev/dri)')
        if kill_after:
            raise SystemExit('--kill-after is for bsxe-vk (PLAN 7.2 HW6: kill -9 during big)')
    else:
        tests = [a for a in argv if not a.startswith('--')]
        if not tests or any(t not in VK_TESTS for t in tests if not t.isdigit()):
            raise SystemExit(f'bsxe-vk needs tests from {", ".join(VK_TESTS)}')
        if any(a in ('--no-check', '--dump', '--icd', '--oracle') for a in argv):
            raise SystemExit('--no-check, --dump, --icd and --oracle are not for hardware runs')
    return argv


def test_script(test, argv, kit_id, run_id, sandboxed, kill_after, metal_route='direct'):
    """The /bin/sh script one test runs on the Surface; it ends by writing the run directory as a tar to stdout."""
    if test == 'metal':
        return metal_script(kit_id, run_id, sandboxed, metal_route)
    kit = f'"{UAPI_KIT_BASE}/{kit_id}"'
    app_map = {
        'headless': 'BigSurfXeProbe-noexc.app',
        'igt': 'BigSurfIgtProbe.app',
        'vk-cts': 'BigSurfVkCtsProbe.app',
    }
    app_name = app_map.get(test, PROBE_APP)
    bundle_id = 'org.bigsurf.BigSurfXeProbeNoexc' if test == 'headless' else PROBE_BUNDLE_ID
    app = f'{kit}/{app_name}'
    if test == 'igt':
        command = f'{kit}/bin/bsxe-igt --testlist {kit}/share/igt-xe/testlist.txt'
        if sandboxed:
            command += f' --probe-exec {app}/Contents/MacOS/BigSurfXeProbe'
    elif test == 'vk-cts':
        if sandboxed:
            command = f'{app}/Contents/MacOS/BigSurfXeProbe vk-cts'
        else:
            command = (f'VK_DRIVER_FILES={kit}/share/vulkan/icd.d/intel_icd.x86_64.json '
                       f'VK_ICD_FILENAMES={kit}/share/vulkan/icd.d/intel_icd.x86_64.json '
                       f'{kit}/bin/bsxe-metal-route --vk-lib {kit}/lib/libvulkan.1.dylib '
                       f'--shaders {kit}/share/vulkan-cts/shaders')
    elif sandboxed:
        command = f'{app}/Contents/MacOS/BigSurfXeProbe {test}'
    elif test == 'xe':
        command = f'{kit}/bin/bsxe-xe'
    else:
        command = f'{kit}/bin/bsxe-vk --icd {kit}/share/vulkan/icd.d/intel_icd.x86_64.json'
    command += ''.join(' ' + shlex.quote(a) for a in argv)
    lines = [
        'umask 077',
        f'R="{UAPI_KIT_BASE}/runs/{run_id}"',
        'mkdir -p "$R" && cd "$R" || exit 90',
        f"/usr/bin/log stream --style ndjson --predicate '{LOG_PREDICATE}' > log-stream.ndjson 2> log-stream.err &",
        'L=$!',
        'sleep 2',
        # Keep inherited DYLD_*, INTEL_DEBUG, ANV_XE2_COMPRESS and cached shaders out of the test.
        f'env -i HOME="$HOME" USER="$USER" PATH=/usr/bin:/bin:/usr/sbin:/sbin MESA_SHADER_CACHE_DISABLE=true '
        f'/bin/sh -c {shlex.quote(command)} > stdout 2> stderr &'
        if (test == 'vk-cts' and not sandboxed) else
        f'env -i HOME="$HOME" USER="$USER" PATH=/usr/bin:/bin:/usr/sbin:/sbin MESA_SHADER_CACHE_DISABLE=true '
        f'{command} > stdout 2> stderr &',
        'P=$!',
        'echo $P > pid',
    ]
    if kill_after:
        lines += [f'( sleep {kill_after:.3f}; kill -9 $P 2>/dev/null && echo killed > killed ) &', 'K=$!']
    elif test in ('igt', 'vk-cts'):
        wdog_s = 55 if test == 'igt' else 30
        lines += [f'( sleep {wdog_s}; kill -9 $P 2>/dev/null && echo timeout > killed ) &', 'K=$!']
    lines += ['wait $P', 'echo $? > exit']
    if kill_after or test in ('igt', 'vk-cts'):
        lines += ['kill $K 2>/dev/null; wait $K 2>/dev/null']
    if test == 'vk-cts':
        if sandboxed:
            ctmp = f'"$HOME/Library/Containers/{bundle_id}/Data/tmp"'
            lines += [
                f'rm -f {ctmp}/deqp.qpa',
                f'if [ -x {app}/Contents/MacOS/deqp-vk ]; then '
                f'env -i HOME="$HOME" USER="$USER" PATH=/usr/bin:/bin:/usr/sbin:/sbin MESA_SHADER_CACHE_DISABLE=true ANV_QUEUE_OVERRIDE=gc=2 '
                f'{app}/Contents/MacOS/BigSurfXeProbe deqp >> stderr 2>&1 & '
                'D=$!; ( sleep 45; kill -9 $D 2>/dev/null && echo deqp-timeout >> stderr ) & DW=$!; '
                'wait $D; echo $? > deqp.exit; kill $DW 2>/dev/null; wait $DW 2>/dev/null; '
                f'if [ -f {ctmp}/deqp.qpa ]; then cp {ctmp}/deqp.qpa deqp.qpa; fi; '
                'else echo 127 > deqp.exit; fi',
            ]
        else:
            lines += [
                f'if [ -x {kit}/bin/deqp-vk ]; then '
                f'env -i HOME="$HOME" USER="$USER" PATH=/usr/bin:/bin:/usr/sbin:/sbin '
                f'MESA_SHADER_CACHE_DISABLE=true ANV_QUEUE_OVERRIDE=gc=2 '
                f'VK_DRIVER_FILES={kit}/share/vulkan/icd.d/intel_icd.x86_64.json '
                f'VK_ICD_FILENAMES={kit}/share/vulkan/icd.d/intel_icd.x86_64.json '
                f'{kit}/bin/deqp-vk --deqp-vk-library-path={kit}/lib/libvulkan.1.dylib '
                f'--deqp-archive-dir={kit}/share/vulkan-cts '
                f'--deqp-caselist-file={kit}/share/vulkan-cts/active-caselist.txt '
                f'--deqp-log-filename=deqp.qpa --deqp-shadercache=disable '
                f'--deqp-log-images=disable --deqp-log-shader-sources=disable '
                f'>> stderr 2>&1 & '
                'D=$!; ( sleep 45; kill -9 $D 2>/dev/null && echo deqp-timeout >> stderr ) & DW=$!; '
                'wait $D; echo $? > deqp.exit; kill $DW 2>/dev/null; wait $DW 2>/dev/null; '
                'else echo 127 > deqp.exit; fi',
            ]
    lines += ['sleep 2', 'kill $L 2>/dev/null; wait $L 2>/dev/null']
    if sandboxed:
        lines += [f'if [ -d "$HOME/Library/Containers/{bundle_id}" ]; then echo present; else echo absent; fi '
                  '> container',
                  f'codesign -d --entitlements - --xml {app} > entitlements.xml 2> entitlements.err']
    lines += ['tar -cf - .']
    return '\n'.join(lines) + '\n'


def unpack_run(data, dest):
    """The run directory's tar -> {name: bytes}; only the known regular files at the top level are taken."""
    files = {}
    try:
        with tarfile.open(fileobj=io.BytesIO(data or b'')) as tar:
            for member in tar.getmembers():
                name = member.name[2:] if member.name.startswith('./') else member.name
                if member.isfile() and name in RUN_FILES:
                    files[name] = tar.extractfile(member).read()
    except tarfile.TarError as error:
        return None, f'run output is not a tar: {error}'
    dest.mkdir(parents=True, exist_ok=True)
    for name, blob in files.items():
        (dest / name).write_bytes(blob)
    return files, None


def judge_test(test, files, kill_after, sandboxed):
    """(status, reason, records, probe) for one run's outputs."""
    text = (files.get('stdout') or b'').decode(errors='replace')
    records, bad = [], 0
    for line in text.splitlines():
        try:
            records.append(json.loads(line))
        except ValueError:
            bad += 1
    exit_text = (files.get('exit') or b'').decode().strip()
    code = int(exit_text) if re.fullmatch(r'[0-9]+', exit_text) else None
    probe = None
    for line in (files.get('stderr') or b'').decode(errors='replace').splitlines():
        if line.startswith('bsxe-probe: '):
            try:
                probe = json.loads(line[len('bsxe-probe: '):])
            except ValueError:
                probe = {'unparsed': line}
    if kill_after:
        if b'killed' in (files.get('killed') or b'') and code == 137:
            return 'pass', f'killed with SIGKILL after {kill_after} s as requested (exit 137)', records, probe
        return 'fail', f'exit {code}: the process ended before the kill', records, probe
    if code is None:
        return 'fail', 'no exit status', records, probe
    if bad:
        return 'fail', f'exit {code}; {bad} stdout line(s) are not JSON', records, probe
    if test == 'headless':
        ok = (code == 0 and len(records) == 1 and records[0].get('provider') == 'BigSurfAccel' and
              bool(re.fullmatch(r'[0-9a-f]{128}', records[0].get('config', ''))) and
              isinstance(records[0].get('query_size'), int) and records[0]['query_size'] > 0)
        why = f'exit {code}; headless get_config and DRM query'
    elif test == 'xe':
        ok = code == 0 and len(records) == 1 and records[0].get('result') == 'pass' and not records[0].get('leak')
        why = (f'exit {code}, result {records[0].get("result")}' + (f', {records[0].get("failed_op")}: '
               f'{records[0].get("reason")}' if records[0].get('result') != 'pass' else '')) if len(records) == 1 \
            else f'exit {code}, {len(records)} result line(s)'
    elif test == 'igt':
        subtests = [r for r in records if r.get('schema') == 'bsxe-igt/1']
        summary = next((r for r in records if r.get('schema') == 'bsxe-igt-summary/1'), None)
        divergences = json.loads((ROOT / 'tests/igt-xe/xnu-expected-divergences.json').read_text())
        allowed_skips = {name for name, record in divergences['expected_subtest_divergences'].items()
                         if record.get('xnu') == 'SKIP' and record.get('reason')}
        failed = [r.get('subtest') for r in subtests if r.get('status') != 'PASS'
                  and not (r.get('status') == 'SKIP' and r.get('subtest') in allowed_skips)]
        ok = (code == 0 and summary is not None and summary.get('pass') is True and not summary.get('leak') and
              any(r.get('status') == 'PASS' for r in subtests) and not failed)
        why = (f'exit {code}; {len(subtests) - len(failed)}/{len(subtests)} IGT subtests ok' +
               (f' (failed: {", ".join(str(x) for x in failed[:5])})' if failed else '') +
               ('; tool leak' if summary and summary.get('leak') else ''))
    elif test == 'vk-cts':
        cases = [r for r in records if r.get('schema') == 'bsxe-vk-cts/1']
        summary = next((r for r in records if r.get('schema') == 'bsxe-vk-cts-summary/1'), None)
        deqp_exit = (files.get('deqp.exit') or b'').decode(errors='replace').strip()
        qpa_text = (files.get('deqp.qpa') or b'').decode(errors='replace')
        qpa_cases = {}
        cur_case = None
        for qline in qpa_text.splitlines():
            if qline.startswith('#beginTestCaseResult '):
                cur_case = qline[len('#beginTestCaseResult '):].strip()
            elif cur_case and '<Result StatusCode="' in qline:
                m = re.search(r'<Result StatusCode="([^"]+)"', qline)
                if m:
                    qpa_cases[cur_case] = m.group(1)
            elif qline.startswith('#endTestCaseResult'):
                cur_case = None
        qpa_ok_codes = ('Pass', 'QualityWarning', 'CompatibilityWarning')
        qpa_failed = [k for k, v in qpa_cases.items() if v not in qpa_ok_codes]
        qpa_passed = [k for k, v in qpa_cases.items() if v == 'Pass']
        deqp_ok = (deqp_exit == '0' and bool(qpa_cases) and bool(qpa_passed) and not qpa_failed)
        ok = (code == 0 and deqp_ok and summary is not None and summary.get('pass') is True and
              summary.get('executed') is True and bool(cases) and
              all(r.get('pass') is True and r.get('executed') is True for r in cases))
        failed = [r.get('case') for r in cases if not r.get('pass') or not r.get('executed')]
        why = (f'exit {code}; dEQP {len(qpa_passed)}/{len(qpa_cases)} pass (exit {deqp_exit or "missing"}); '
               f'{len(cases) - len(failed)}/{len(cases)} Metal-route cases pass' +
               (f' (dEQP failed: {", ".join(qpa_failed[:3])})' if qpa_failed else '') +
               (f' (Metal failed: {", ".join(str(x) for x in failed[:3])})' if failed else ''))
    else:
        ok = code == 0 and bool(records) and all(r.get('pass') is True for r in records)
        why = f'exit {code}; ' + ', '.join(f'{r.get("test")}={"pass" if r.get("pass") else "FAIL"}' for r in records)
    return ('pass' if ok else 'fail'), why, records, probe


def sandbox_proof(files, probe, no_exception=False):
    """SANDBOX-PROOF: the wrapper saw itself sandboxed in its container, the container exists, entitlements match."""
    problems = []
    bundle_id = 'org.bigsurf.BigSurfXeProbeNoexc' if no_exception else PROBE_BUNDLE_ID
    expected_entitlements = {'com.apple.security.app-sandbox': True} if no_exception else PROBE_ENTITLEMENTS
    if not probe or probe.get('sandboxed') is not True:
        problems.append(f'wrapper header {probe!r}')
    elif not str(probe.get('home', '')).endswith(f'/Library/Containers/{bundle_id}/Data'):
        problems.append(f'HOME {probe.get("home")!r} is not the container')
    if (files.get('container') or b'').strip() != b'present':
        problems.append('no ~/Library/Containers/' + bundle_id)
    try:
        ents = plistlib.loads(files.get('entitlements.xml') or b'') if (files.get('entitlements.xml') or b'').strip() \
            else {}
    except Exception as error:
        ents = {'unreadable': str(error)}
    if ents != expected_entitlements:
        problems.append(f'entitlements {ents}')
    return ('fail' if problems else 'pass'), '; '.join(problems) or ('sandboxed, no temporary exception' if no_exception else 'sandboxed, container present, app-sandbox plus the A-SB-1 user-client exception')


def uapi_test(root, args, transport=None, tool=None, sleep=time.sleep, clock=time.monotonic):
    """`uapi --test xe|vk`: run one D2 test (optionally --rounds times) in the open window; 0 pass, 1 not, 3 refused."""
    if args.output.exists():
        raise SystemExit(f'output must not exist: {args.output}')
    argv = test_argv(args.test, args.args, args.sandboxed, args.kill_after)
    if not 1 <= args.rounds <= 5:
        raise SystemExit('--rounds takes 1..5')
    if args.test == 'metal' and args.metal_route == 'direct' and args.rounds != 3:
        raise SystemExit('Metal direct acceptance requires --rounds 3')
    # bsxe-vk big runs about 0.15 s on the Surface (b19), so a kill inside it needs a fraction of a second
    if args.kill_after and not 0.01 <= args.kill_after <= 30:
        raise SystemExit('--kill-after takes 0.01..30 seconds')
    everyday = args.window is None
    if everyday and args.test not in ('igt', 'vk-cts'):
        raise SystemExit(f'--test {args.test} requires --window from remote --uapi open')
    window = None if everyday else load_window(args.window)
    if tool is None:
        tool = runpy.run_path(str(root / 'tools/stage-xe.py'))
    try:
        kit, meta = tool['verify_userland_kit'](args.userland)
    except tool['StageError'] as error:
        raise SystemExit(f'--userland: {error}') from None
    kit_tool = meta.get('tool')
    is_metal_kit = kit_tool == 'userspace/BigSurfMetal/probe/prepare-kit.py'
    if args.test == 'igt':
        if kit_tool != 'tools/build-igt-xe.py':
            raise SystemExit(f'--test igt requires a tools/build-igt-xe.py kit (got {kit_tool})')
    elif args.test == 'vk-cts':
        if kit_tool != 'tools/build-vulkan-cts.py':
            raise SystemExit(f'--test vk-cts requires a tools/build-vulkan-cts.py kit (got {kit_tool})')
    else:
        if (args.test == 'metal') != is_metal_kit or kit_tool in ('tools/build-igt-xe.py', 'tools/build-vulkan-cts.py'):
            raise SystemExit('Metal tests require a Metal kit; D2 tests require a D2 kit')
    if args.test in ('metal', 'igt', 'vk-cts') and not re.fullmatch(r'[A-Za-z0-9][A-Za-z0-9._-]{0,50}', args.output.name):
        raise SystemExit('Evidence directory name must use letters, digits, dot, underscore or hyphen')
    output = args.output.resolve()
    output.mkdir(parents=True)
    args.stage = f'uapi-{args.test}'
    if transport is None:
        transport = tool['make_transport'](args.host, args.access)
    run = Remote(root, output, args, transport, tool, sleep, clock)
    started = clock()
    rows = []
    checks = run.prechecks(None, everyday_suite=everyday)
    d2_prechecks(run, checks, window)
    view = run.before.get('view')
    checks.append({'check': 'RUN-WINDOW-OPEN', 'pass': bool(view) and view['state']['kind'] == 'open',
                   'value': view['state'] if view else None, 'details': 'the driver uAPI must already be open'})
    try:
        remote = tool['remote_userland_hashes'](run.t, meta['id'])
    except tool['StageError'] as error:
        remote = None
        run.save('userland-error.txt', str(error).encode())
    local = tool['tree_hashes'](kit)
    checks.append({'check': 'RUN-USERLAND', 'pass': remote == local, 'value': meta['id'],
                   'details': f'~/bigsurf-xe/{meta["id"]} holds the kit byte for byte (stage-xe.py push-userland)'})
    if precheck_rows(run, args, checks, rows):
        return finish_uapi(run, args, rows, checks, started, refused=True)
    rounds, processes, records_all, probes, run_events = [], 0, [], [], []
    metal_caches = set()
    discovery = args.test == 'metal' and args.metal_route == 'discovery'
    metal_clients_baseline = None
    ring = ring_before = tool['read_log_ring'](run.t)
    run.save('log-ring-before.bin', ring or b'')
    known = parse_log_text((ring or b'').replace(b'\0', b'').decode(errors='replace'), strict_events=False)['events']
    base_seq = max((e['seq'] for e in known), default=0)   # this run's events are the ones after it
    if everyday:
        window = {'stats_open': None, 'accel': None}
    for number in range(1, args.rounds + 1):
        label = f'round-{number}'
        before, why_before = read_stats(run, f'{label}/before')
        accel_before, accel_before_error = accel_view(run, f'{label}/before')
        if everyday and number == 1:
            window = {'stats_open': before, 'accel': accel_before}
        if (args.test == 'metal' or everyday) and (before is None or accel_before_error):
            rows.append((f'{args.test.upper()}-BASELINE-{number}', 'fail', why_before or accel_before_error or 'missing counter baseline'))
            break
        if discovery and not uapi_settled(before, window['stats_open'], discovery=True):
            rows.append((f'METAL-BASELINE-{number}', 'fail', 'live counters differ from window-open or operation inflight'))
            break
        metal_before, metal_before_error = metal_accel_view(run, f'{label}/before') if args.test == 'metal' else (None, None)
        if discovery and metal_before and not metal_before_error:
            clients = metal_client_identities(metal_before)
            if metal_clients_baseline is None: metal_clients_baseline = clients
        else:
            clients = []
        if args.test == 'metal' and (metal_before_error or not metal_before['present'] or
                                      (clients != metal_clients_baseline if discovery else bool(metal_before['drm_clients']))):
            rows.append((f'METAL-ACCEL-BEFORE-{number}', 'fail', metal_before_error or str(metal_before)))
            break
        if args.test == 'metal':
            script = test_script(args.test, argv, meta['id'], f'{output.name}-{number}', args.sandboxed, args.kill_after, args.metal_route)
        else:
            script = test_script(args.test, argv, meta['id'], f'{output.name}-{number}', args.sandboxed, args.kill_after)
        run.save(f'{label}/script.sh', script.encode())
        result = run.t.run('/bin/sh -c ' + shlex.quote(script), timeout=UAPI_RUN_BUDGET_S + 120)
        processes += 1
        if args.test == 'metal':
            run.save(f'{label}/transport.stdout', result.stdout or b'')
            run.save(f'{label}/transport.stderr', result.stderr or b'')
        files, why_tar = unpack_run(result.stdout, output / label / 'remote')
        if args.test == 'metal' and result.returncode != 0:
            rows.append((f'METAL-TRANSPORT-{number}', 'fail', f'ssh exit {result.returncode}'))
        if files is None and args.test != 'metal':
            rows.append((f'TEST-ROUND-{number}', 'fail', f'ssh exit {result.returncode}: {why_tar}'))
            break
        if files is None:
            files = {}
            status, reason, records, probe = 'fail', f'ssh exit {result.returncode}: {why_tar}', [], None
        elif args.test == 'metal':
            status, reason, records, probe = judge_metal(files, args.sandboxed, getattr(args, 'metal_route', 'direct'))
        else:
            status, reason, records, probe = judge_test(args.test, files, args.kill_after, args.sandboxed)
        if args.test == 'metal' and status == 'pass':
            cache_path = probe['cache'][0]['air_cache']
            if cache_path in metal_caches:
                status, reason = 'fail', 'Metal AIR cache reused across rounds'
            metal_caches.add(cache_path)
        records_all.append(records)
        probes.append(probe)
        round_row = len(rows)
        rows.append((f'TEST-ROUND-{number}', status, reason))
        if args.sandboxed and args.test != 'metal':
            rows.append((f'SANDBOX-PROOF-{number}', *sandbox_proof(files, probe, args.test == 'headless')))
        round_events = []
        if args.test == 'metal' and 'log-stream.ndjson' not in files:
            rows.append((f'LOG-STREAM-{number}', 'fail', 'Metal log stream evidence missing'))
        else:
            try:
                stream = parse_log_ndjson((files.get('log-stream.ndjson') or b'').decode(errors='replace'),
                                          strict_events=False)
                round_events = stream['events']
                run_events += round_events
            except FormatError as error:
                rows.append((f'LOG-STREAM-{number}', 'fail', str(error)))
        after, why_after, previous = None, None, None
        for attempt in range(UAPI_QUIET_TRIES):
            after, why_after = read_stats(run, f'{label}/after')
            if everyday or after is None or (uapi_settled(after, window['stats_open'], discovery=discovery) and
                                             uapi_malloc_settled(previous, after)):
                break
            previous = after
            sleep(1)
        settled = tool_leak_settled(args.test, status, records, after, window['stats_open'])
        if settled:
            rows[round_row] = (f'TEST-ROUND-{number}', 'pass', settled)
        accel_after, accel_error = accel_view(run, f'{label}/after')
        if accel_after is None:
            rows.append((f'UAPI-ACCEL-{number}', 'fail', accel_error))
        else:
            # Desktop clients can open and close while the suite runs. An
            # isolated window admits only the test's accelerator client.
            opened = bool((window.get('accel') or {}).get('present'))
            ok = accel_after['present'] == opened and (everyday or not accel_after['clients'])
            rows.append((f'UAPI-ACCEL-{number}', 'pass' if ok else 'fail',
                         f'present={accel_after["present"]} (window: {opened}), {len(accel_after["clients"])} '
                         f'client(s) after the test; before: {len((accel_before or {}).get("clients", []))}'))
        if args.test == 'metal':
            metal_after, metal_error = metal_accel_view(run, f'{label}/after')
            ok = not metal_error and metal_after['present'] and (
                metal_client_identities(metal_after) == metal_clients_baseline
                if discovery else not metal_after['drm_clients'])
            rows.append((f'METAL-ACCEL-AFTER-{number}', 'pass' if ok else 'fail', metal_error or str(metal_after)))
            round_ring = tool['read_log_ring'](run.t)
            run.save(f'{label}/log-ring.bin', round_ring or b'')
            if round_ring is None:
                rows.append((f'METAL-SAFETY-{number}', 'fail', 'round log ring unavailable'))
            else:
                ring_events = parse_log_text(round_ring.replace(b'\0', b'').decode(errors='replace'), strict_events=False)['events']
                safety, _ = run_flags(None, [e for e in round_events + ring_events if e['seq'] > base_seq], 0)
                bad = sorted({'wdog', 'uapi-overrun'} & set(safety))
                rows.append((f'METAL-SAFETY-{number}', 'fail' if bad else 'pass', ', '.join(bad) or 'no watchdog or uAPI overrun'))
        rounds.append({'before': before, 'after': after, 'errors': [w for w in (why_before, why_after) if w]})
        if args.test == 'metal':
            round_leak = leak_rule(window['stats_open'], rounds, processes, discovery=discovery)
            if (result.returncode != 0 or status != 'pass' or not ok or round_leak['status'] != 'pass' or
                    any(row[1] == 'fail' for row in rows[round_row:])):
                break
    # IGT execs one process per subtest. The CTS probe and dEQP are separate
    # processes even though they share one round directory.
    if args.test == 'igt':
        processes = sum(r.get('schema') == 'bsxe-igt/1' for records in records_all for r in records)
    elif args.test == 'vk-cts':
        processes *= 2
    if everyday:
        # The desktop shares jobs, live objects, and allocator pools. Device
        # faults still invalidate a run regardless of which client caused them.
        problems = []
        for i, pair in enumerate(rounds, 1):
            before, after = pair['before'], pair['after']
            if before is None or after is None:
                problems.append(f'round {i}: missing GPU counter record')
                continue
            for key in UAPI_FATAL_DELTAS:
                if after[key] > before[key]:
                    problems.append(f'round {i}: {key} grew by {after[key] - before[key]}')
            for key in ('gt-resets', 'wedged'):
                if after[key]:
                    problems.append(f'round {i}: {key}={after[key]}')
        if not rounds:
            problems.append('no completed round')
        accounting = {'desktop_health': {'status': 'fail' if problems else 'pass', 'problems': problems}}
        rows.append(('UAPI-DESKTOP-HEALTH', accounting['desktop_health']['status'],
                     '; '.join(problems) or 'no GPU faults in the desktop counter snapshots'))
        crit = window_crit(rounds[0]['before'], rounds[-1]['after'])[2] if rounds else None
    else:
        leak = leak_rule(window['stats_open'], rounds, processes, discovery=discovery)
        accounting = {'leak': leak}
        rows.append(('UAPI-LEAK', leak['status'], '; '.join(leak['problems']) or
                     'live counters back to baseline' + (f'; {"; ".join(leak["notes"])}' if leak['notes'] else '')))
        crit = leak['crit']
    rows.append(('UAPI-CRIT', 'missing' if not crit else ('fail' if crit['crit-over-1ms'] else 'pass'),
                 f'crit-over-1ms +{crit.get("crit-over-1ms")}, crit-max-us {crit.get("crit-max-us-before")} -> '
                 f'{crit.get("crit-max-us-after")}' if crit else 'counter record missing'))
    after_snap = run.snapshot('after')
    ring = tool['read_log_ring'](run.t)
    run.save('log-ring.bin', ring or b'')
    logs = {'show': {'events': run_events, 'errors': [], 'sequence': []},
            'ring': parse_log_text((ring or b'').replace(b'\0', b'').decode(errors='replace'), strict_events=False)
            if ring is not None else None}
    events, conflicts, unknown = merge_events(logs)
    mine = [e for e in events if e['seq'] > base_seq]
    flags, _ = run_flags(None, mine, 0)
    refusals, refusal_problems = uapi_refusals(mine, prior=known)
    view_after = after_snap['view']
    state = view_after['state']['kind'] if view_after else None
    rows.append(('UAPI-WINDOW-STILL-OPEN', 'pass' if state == 'open' else 'fail', f'state {state} after the test'))
    rows.append(('UAPI-OVERRUN', 'fail' if {'uapi-overrun', 'wdog'} & set(flags) else 'pass',
                 ', '.join(sorted({'uapi-overrun', 'wdog'} & set(flags))) or 'no overrun or watchdog event'))
    rows.append(('UAPI-REFUSAL-LOG', 'fail' if refusal_problems else 'pass',
                 '; '.join(p['problem'] for p in refusal_problems) or f'{len(refusals)} refusal(s) logged in the run'))
    status, reason = registry_sysctl_rows(after_snap)
    rows.append(('REGISTRY-SYSCTL-AGREE', status, reason))
    rows.extend(log_rows(logs, events, conflicts, unknown, view_after, None))
    kmsg = kmsg_lines(ring, ring_before) if ring is not None else None
    rows.append(('XE-KMSG', 'info', 'log ring not read' if kmsg is None else f'{len(kmsg)} line(s) in the run'))
    liveness = capture_liveness(run)
    run.save('liveness.json', liveness)
    before_pid, after_pid = liveness['windowserver_pid_before'], liveness['windowserver_pid_after']
    rows.append(('LIVENESS-WINDOWSERVER', 'pass' if before_pid and before_pid == after_pid else 'fail',
                 f'pid {before_pid} -> {after_pid}'))
    if not everyday:
        rows.append(('LIVENESS-IONDRV', 'pass' if liveness['iondrv'] else 'fail',
                     f'{liveness["iondrv"]} IONDRVFramebuffer service(s)'
                         + (' incl. the adopted BigSurfFramebuffer' if 'adopted_framebuffer' in liveness else '')))
    rows.append(('LIVENESS-SSH', 'pass' if liveness['ssh'] else 'fail', 'second ssh round trip'))
    detail = {'test': args.test, 'argv': argv, 'sandboxed': args.sandboxed, 'rounds_requested': args.rounds,
              'kill_after': args.kill_after, 'kit': meta['id'], 'window': str(args.window) if args.window else None, **accounting,
              'rounds': rounds, 'records': records_all, 'probes': probes, 'flags': flags, 'refusals': refusals,
              'run_events': [e['text'] for e in mine], 'unknown_events': unknown, 'conflicts': conflicts,
              'kmsg': kmsg, 'liveness': liveness, 'registry_after': _view_summary(view_after),
              'sysctl_after': after_snap.get('sysctl'), 'results_after': after_snap.get('results')}
    if args.test == 'metal':
        detail['metal_route'] = args.metal_route
        detail['metal_variant'] = 'sandbox' if args.sandboxed else 'plain'
    return finish_uapi(run, args, rows, checks, started, detail=detail, flags=flags)


def finish_uapi(run, args, rows, checks, started, refused=False, detail=None, flags=()):
    table = [{'check': c, 'status': s, 'step': 'uapi', 'reason': r} for c, s, r in rows]
    passed = not refused and bool(table) and all(r['status'] in ('pass', 'forced', 'info') for r in table)
    code = 3 if refused else (0 if passed else 1)
    summary = {'passed': passed, 'refused_by_prechecks': refused, 'stage': args.stage,
               'verdict': 'refused' if refused else ('pass' if passed else 'fail'), 'flags': sorted(flags),
               'forced_prechecks': [c['check'] for c in checks if c.get('forced')],
               'run_conditions_met': bool(checks) and all(c['pass'] for c in checks),
               'hardware_qualified': False, 'host': run.t.host,
               'steps': [{k: s[k] for k in ('step', 'status', 'title', 'evidence')} for s in run.steps],
               'acceptance': table}
    record = dict(summary, schema=1, tool='tools/test-gpu-xe.py uapi', argv=sys.argv,
                  elapsed_s=round(run.clock() - started, 3), prechecks=checks, uapi=detail,
                  limitations=REMOTE_LIMITATIONS + UAPI_LIMITATIONS)
    record['evidence_sha256'] = {str(p.relative_to(run.output)): sha256(p) for p in sorted(run.output.rglob('*'))
                                 if p.is_file()}
    (run.output / 'report.json').write_text(json.dumps(record, indent=2, default=str) + '\n')
    (run.output / 'summary.json').write_text(json.dumps(summary, indent=2, default=str) + '\n')
    lines = [f'BigSurfXe uapi {args.stage} on {run.t.host} -> {run.output}',
             f'passed={passed} flags={",".join(summary["flags"]) or "-"} '
             f'run_conditions_met={summary["run_conditions_met"]} hardware_qualified=false', '', 'Prechecks:']
    lines += [f'  {"pass" if c["pass"] else ("forced" if c.get("forced") else "fail"):6} {c["check"]:26} '
              f'{json.dumps(c["value"], default=str)}' for c in checks]
    lines += ['', 'Verdicts:'] + [f'  {r["status"]:8} {r["check"]:22} {r["reason"]}' for r in table]
    if (detail or {}).get('kmsg') is not None:
        lines += kmsg_section(detail['kmsg'])
    (run.output / 'summary.txt').write_text('\n'.join(lines) + '\n')
    print('\n'.join(lines))
    return code, summary


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    sub = parser.add_subparsers(dest='command', required=True)
    h = sub.add_parser('host', help='D0 host acceptance; writes one evidence directory')
    h.add_argument('--output', type=Path, required=True, help='new directory for evidence')
    h.add_argument('--with-build', action='store_true', help='run build-xe twice and report its audits')
    h.add_argument('--developer-dir', type=Path, default=Path('/Applications/Xcode.app/Contents/Developer'))
    h.add_argument('--deps', type=Path, default=ROOT / 'build/typecover-deps')
    h.add_argument('--kdk', type=Path, default=ROOT / 'build/kdk-25G241-expanded/KDK.pkg/Payload')
    h.add_argument('--build-timeout', type=int, default=4 * 3600)
    h.add_argument('--suite-timeout', type=int, default=1800)
    r = sub.add_parser('remote', help='D1: run one stage on the Surface over ssh; writes one evidence directory')
    r.add_argument('--host', help='ssh target (default user@host from private/surface-access.json)')
    r.add_argument('--access', type=Path, default=ROOT / 'private/surface-access.json')
    which = r.add_mutually_exclusive_group(required=True)
    which.add_argument('--stage', type=stage_arg, metavar='STAGE',
                       help='1..6, rc6, abort (99), collect (no request, no prechecks) or a range A-B within 1-5 '
                            '(stages in order into <output>-sA..-sB, stopping at the first that does not pass)')
    which.add_argument('--uapi', choices=('open', 'close'),
                       help='D2: open or close the userspace window (sub-stage U, debug.bigsurfxe_uapi)')
    r.add_argument('--window', type=Path, help='with --uapi close: the evidence directory of the --uapi open run')
    r.add_argument('--output', type=Path, required=True, help='new directory for evidence')
    r.add_argument('--force-precheck', action='append', default=[], type=precheck_name, metavar='RUN-NAME',
                   help='run although this precheck failed (repeatable; RUN-LEASE, RUN-BOOTARGS-* and '
                        'RUN-RAM-SCANOUT never)')
    r.add_argument('--wait-uptime', type=int, default=0, metavar='SECONDS',
                   help=f'before the prechecks, poll every {WAIT_UPTIME_POLL_S} s (at most {WAIT_UPTIME_CAP_S} s) '
                        'until the Surface has been up SECONDS')
    r.add_argument('--since', type=Path, help='with --stage collect: an earlier evidence directory; panic reports '
                                              'it holds are not copied again')
    r.add_argument('--lease-holder', default='D')
    r.add_argument('--wdog', type=int, default=0, help='watchdog override in seconds for this stage (5..600)')
    r.add_argument('--scan-full', type=int, choices=(0, 1), default=None,
                   help='write debug.bigsurfxe_ggtt_scan_full before the request (stage 2: 1 = full GGTT scan)')
    r.add_argument('--sudo', choices=('password', 'helper'), default='password',
                   help='sysctl writes via sudo -S with the stored password, or the xe-stage helper verb')
    r.add_argument('--ram-scanout', action='store_true',
                   help='#102 combined boot with DisplayEarly\'s RAM scanout: RUN-RAM-SCANOUT and RAM-SCANOUT-STAGE '
                        'instead of RUN-BOOTARGS-TLBTO; bigsurf-ram*/bigsurf-ggtt-* are not conflicts')
    u = sub.add_parser('uapi', help='D2: run bsxe-xe or bsxe-vk on the Surface inside the open window; one evidence '
                                     'directory')
    u.add_argument('--test', required=True, choices=('xe', 'vk', 'headless', 'metal', 'igt', 'vk-cts'),
                   help='bsxe-xe, bsxe-vk, headless, metal, igt (#475), or vk-cts (#481)')
    u.add_argument('--window', type=Path, help='remote --uapi open evidence directory; omit for igt or vk-cts on an everyday boot')
    u.add_argument('--userland', type=Path, required=True,
                   help='the userland kit pushed with stage-xe.py push-userland (bundle/build.py output)')
    u.add_argument('--output', type=Path, required=True, help='new directory for evidence')
    u.add_argument('--metal-route', choices=('direct', 'discovery'), default='direct', help='Metal provider route')
    u.add_argument('--sandboxed', action='store_true', help='run through BigSurfXeProbe.app (App Sandbox)')
    u.add_argument('--rounds', type=int, default=1, help='identical runs (1..5); >= 3 judges pools (PLAN 8.3)')
    u.add_argument('--kill-after', type=float, default=0,
                   help='bsxe-vk: SIGKILL after this many seconds, fractions allowed (HW6)')
    u.add_argument('--host', help='ssh target (default user@host from private/surface-access.json)')
    u.add_argument('--access', type=Path, default=ROOT / 'private/surface-access.json')
    u.add_argument('--force-precheck', action='append', default=[], type=precheck_name, metavar='RUN-NAME',
                   help='run although this precheck failed (repeatable; RUN-LEASE, RUN-BOOTARGS-* and '
                        'RUN-RAM-SCANOUT never)')
    u.add_argument('--lease-holder', default='D')
    u.add_argument('--sudo', choices=('password', 'helper'), default='password')
    u.add_argument('--ram-scanout', action='store_true',
                   help='#102 combined boot: the remote --ram-scanout prechecks (leak_rule keeps gt-resets 0)')
    u.add_argument('args', nargs=argparse.REMAINDER, help='after --: the tool arguments, e.g. -- store --engine ccs0 '
                                                          '--caching wb')
    args = parser.parse_args(argv)
    if args.command == 'uapi':
        code, _ = uapi_test(ROOT, args)
        return code
    if args.command == 'host':
        code, _ = host(ROOT, args)
        return code
    if args.command == 'remote':
        code, _ = remote(ROOT, args)
        return code
    return 2


if __name__ == '__main__':
    raise SystemExit(main())
