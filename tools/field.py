#!/usr/bin/env python3
"""Field reports (#871): the device agent's side of docs/field-reports.md.

  field.py mark "text" [--category C]   one mark through the recorder's socket (bigsurf-field, #881)
  field.py list [--runs DIR]            the field runs on this machine, newest first
  field.py packet RUN [--field-dir D]   packet.json and issue.md of a run (#884): the issue draft in the
                                        two-section format, light redaction applied (private/field.json "redact");
                                        with the recorder's window (#872) a table of the 10 minutes before the mark
  field.py file RUN                     file one run (#876): update the open issue with its `Field signature:`
                                        line, or create one in project 2 with Lane, Area, Priority, Status Todo,
                                        its parent and an open milestone; resumable (RUN/state.json)
  field.py sync                         file the outbox (/Users/Shared/bigsurf/field/outbox), oldest first, by
                                        hand; nothing runs it on a schedule (owner 2026-11-28)
  field.py pull RUN [--output DIR]      download and extract a filed bundle from GitHub releases (default
                                        private/field/<run>/), with zero SSH contact to the Surface (#875)
  field.py export --since 30d          the recorder's telemetry (#877, #887) as per-segment aggregates (power
           [--telemetry-dir DIR] [--output RUN]   source, display state; drain, V x I, pkg/core/gt/psys RAPL energy,
                                        CPU/GT, temperatures, cap trips, stalls/lates, policy arm) in
                                        RUN/export.json; tools/field-report.py prints the four summary tables
  field.py mem [--since 1d] [--every N] the memory-growth keys of the telemetry samples (#1055) as a table:
           [--telemetry-dir DIR]        WindowServer's footprint and pid, the xe driver's BO, TTM, pool, mapped and
                                        malloc MiB, free memory, VM pressure; boots and WindowServer restarts as
                                        separator lines, then the growth per hour of each WindowServer lifetime
  field.py uninstall --lease-holder L   stop bigsurf-field, remove it and bring org.bigsurf.stall back

Also reached as `python3 -I tools/bigsurf.py field ...`. RUN is a run directory or its name under --runs.
Categories: lag input display network battery audio crash other.
"""
import argparse
import gzip
import io
import json
import os
import re
import secrets
import socket
import struct
import subprocess
import sys
import tarfile
import tempfile
import time
from pathlib import Path, PurePosixPath

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / 'tools'))
import field_reduce as fr  # noqa: E402

RUNS = Path('/Users/Shared/bigsurf/runs')
FIELD_DIR = Path('/Users/Shared/bigsurf/field')
SOCKET = '/var/run/bigsurf-field.sock'
CONFIG = ROOT / 'config/field.json'
PRIVATE = ROOT / 'private/field.json'
EVERYDAY = ROOT / 'config/everyday-args.txt'
INSTALLS = ROOT / 'private/bigsurf-installs.json'
CATEGORIES = ('lag', 'input', 'display', 'network', 'battery', 'audio', 'crash', 'other')

# The acceptance placeholder of a new draft: an instrument reading to be taken in ordinary use (the device agent
# narrows it once the cause is known).
ACCEPTANCE = {
    'lag': 'a mark during the same action shows flip intervals within 2 refresh periods in `snap/flips.bin` '
           'for the 2 s after it, and `ws.sample` holds no frame of ours above 50 %',
    'input': '`HIDInputLateReports` and `HIDReportCallLate` stay 0 over a day of use (`snap/cover-hid.json`)',
    'display': 'the readings of `snap/framebuffer.json` and `snap/display-report.json` match the mode the panel '
               'shows, with no failed flip in `snap/flip-heads.bin`',
    'network': '`RecoveryState` and `LastFirmwareCommandError` unchanged over a day of use (`snap/wifi.json`)',
    'battery': 'the discharge rate of `snap/battery.json` at idle matches the previous build\'s within 10 %',
    'audio': 'no underrun counted over a day of use',
    'crash': 'no new report of the same signature over a week of use',
    'other': 'the reading named in Findings returns to its normal value',
}


def load_config():
    return json.loads(CONFIG.read_text())


def private_config():
    """private/field.json: the salt of the network tokens and the redaction level; made once, mode 0600."""
    try:
        data = json.loads(PRIVATE.read_text())
    except (OSError, ValueError):
        data = {}
    if not data.get('salt'):
        data.setdefault('redact', 'light')
        data['salt'] = secrets.token_hex(16)
        PRIVATE.parent.mkdir(parents=True, exist_ok=True)
        fd = os.open(PRIVATE, os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600)
        with os.fdopen(fd, 'w') as f:
            json.dump(data, f, indent=2)
    return data


# ---------------------------------------------------------------- mark and list

def ask(request, path=SOCKET, timeout=10):
    s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    s.settimeout(timeout)
    try:
        s.connect(path)
        s.sendall((request + '\n').encode())
        s.shutdown(socket.SHUT_WR)
        out = b''
        while True:
            b = s.recv(4096)
            if not b:
                break
            out += b
    finally:
        s.close()
    return out.decode(errors='replace').strip()


def clean(text):
    return ' '.join(str(text).split())


def mark(text, category='', path=SOCKET):
    if category and category not in CATEGORIES:
        raise SystemExit(f'field: category must be one of {" ".join(CATEGORIES)}')
    try:
        reply = ask(f'mark\tcli\t{category}\t{clean(text)}', path)
    except OSError as e:
        raise SystemExit(f'field: the recorder does not answer at {path} ({e}); python3 -I tools/bigsurf.py '
                         'install field --lease-holder <lane>')
    print(reply)
    return 0 if reply.startswith('ok') else 1


def list_runs(runs=RUNS):
    rows = []
    for d in sorted(Path(runs).glob('field-*'), reverse=True):
        inc = fr.incident(d)
        h = fr.read_json(d, 'FINAL-handoff.json') or {}
        cases = h.get('cases', [])
        bad = sum(1 for c in cases if c.get('status') != 'ok')
        done = 'end_utc' in h
        rows.append(f'{d.name}  {inc.get("trigger", "?")}:{inc.get("category") or "-"}  snap_ms={inc.get("snap_ms")}  '
                    f'{"complete" if done else "phase B running"}  unavailable={bad}/{len(cases)}  '
                    f'{"issue.md" if (d / "issue.md").is_file() else "no draft"}  {clean(inc.get("note", ""))[:50]}')
    print('\n'.join(rows) or f'no field runs under {runs}')
    return 0


# ---------------------------------------------------------------- packet

def git_head():
    r = subprocess.run(['git', '-C', str(ROOT), 'rev-parse', 'HEAD'], capture_output=True, text=True)
    d = subprocess.run(['git', '-C', str(ROOT), 'status', '--porcelain', '--untracked-files=no'],
                       capture_output=True, text=True)
    return r.stdout.strip() or None, bool(d.stdout.strip())


def first_props(entries, keys):
    """The wanted properties of a registry readout (a list of {class, name, properties})."""
    out = {}
    for e in entries or []:
        for k in keys:
            v = e.get('properties', {}).get(k)
            if v is not None and k not in out:
                out[k] = v if not isinstance(v, str) else v[:300]
    return out


def identity(run, inc, boot, installs):
    """Item 3 of the device agent's job: what was built, loaded and configured at the mark."""
    head, dirty = git_head()
    ident = {'clone_head': head, 'clone_dirty': dirty}
    loaded = ' '.join(boot.get('kexts', [])) if boot else ''
    comps = {}
    for cid, rec in sorted((installs or {}).items()):
        row = {'build': rec.get('provision_build') or rec.get('kit')}
        if rec.get('loaded'):
            row['loaded'] = {bid: ('loaded' if uuid.upper() in loaded.upper() else 'NOT LOADED with that UUID')
                             if boot else 'no boot record' for bid, uuid in rec['loaded'].items()}
        comps[cid] = row
    ident['components'] = comps
    running = (boot or {}).get('bootargs')
    if running is not None and EVERYDAY.is_file():
        ident['boot_args'] = fr.boot_args_diff(running, EVERYDAY.read_text().strip())
    ident['os_build'] = (boot or {}).get('os_build')
    ident['metal_plugin'] = (fr.read_text(run, 'snap/metal-plugin.txt') or '').strip() or None
    state = fr.read_json(run, 'snap/shader-state.json') or {}
    nir = fr.read_json(run, 'snap/shader-nir-state.json') or {}
    ident['shader_store'] = {k: v for k, v in (('state', {x: state.get(x) for x in ('complete', 'recipes', 'deferred')
                                                           if x in state}),
                                                ('nir', {x: nir.get(x) for x in ('complete', 'recipes', 'deferred')
                                                         if x in nir})) if v}
    fb = fr.read_json(run, 'snap/framebuffer.json')
    ident['display'] = first_props(fb, ('BigSurfFramebufferModes', 'BigSurfPanelTiming', 'BigSurfAccelVRR',
                                        'IOFBCurrentPixelClock', 'IOFBCurrentPixelCount'))
    batt = fr.read_text(run, 'post/pmset-batt.txt') or ''
    m = re.search(r"Now drawing from '([^']+)'", batt)
    ident['power_source'] = m.group(1) if m else None
    gpu = fr.read_text(run, 'snap/gpu-power.txt') or ''
    m = re.search(r'\bact=(\d+)', gpu)
    ident['gt_act_mhz'] = int(m.group(1)) if m else None
    cap = re.search(r'\bcapped=(\d+)', fr.read_text(run, 'snap/power-status.txt') or '')
    ident['thermal_cap'] = int(cap.group(1)) if cap else None
    ident['cover'] = first_props(fr.read_json(run, 'snap/sam.json'), ('TypeCoverConnected',)).get('TypeCoverConnected')
    ident['links'] = {'wifi': first_props(fr.read_json(run, 'snap/wifi.json'),
                                          ('Stage', 'RecoveryState', 'TxRateKbps', 'LinkWidthMHz', 'Band')),
                      'bluetooth': first_props(fr.read_json(run, 'snap/bluetooth.json'),
                                               ('LastStage', 'TransportFault', 'FirmwarePowerState'))}
    return ident


def unread(handoff):
    return [{'id': c.get('id'), 'status': c.get('status'), 'issue': c.get('issue')}
            for c in handoff.get('cases', []) if c.get('status') != 'ok']


def packet(run, field_dir=FIELD_DIR, root=ROOT, atos=None):
    """packet.json content of a run (before redaction)."""
    run = Path(run)
    inc = fr.incident(run)
    handoff = fr.read_json(run, 'FINAL-handoff.json') or {}
    boot = fr.read_json(field_dir, f'boots/{inc.get("boot", "")}.json')
    try:
        installs = json.loads(INSTALLS.read_text())
    except (OSError, ValueError):
        installs = boot.get('installs') if boot else None
    cfg = load_config()
    products = fr.build_products(root)
    frames = {}
    for rel in ('post/ws.sample', 'post/front.sample'):
        text = fr.read_text(run, rel, 8 << 20)
        if text:
            frames[rel] = fr.resolve_frames(text, products, atos=atos)
    procs = fr.read_json(run, 'post/processes.json')
    sig = inc.get('signature') or 'owner:none'
    return {
        'v': 1, 'run': run.name, 'signature': sig, 'sig6': fr.sig6(sig),
        'title': (f'Field: {inc.get("category") or "mark"}: {clean(inc.get("note", ""))[:70] or "owner mark"}'
                  if inc.get('trigger', 'owner') == 'owner'
                  else f'Field {sig}: {clean(inc.get("note", ""))[:70] or "automatic trigger"}'),
        'parent': cfg['categories'].get(inc.get('category') or 'other', {}),
        'incident': {k: inc.get(k) for k in ('t', 'tick', 'boot', 'trigger', 'via', 'category', 'note', 'readout',
                                             'snap_ms', 'phase_b_ms', 'occurrences', 'recorder')},
        'identity': identity(run, inc, boot, installs),
        'reduced': {'flips': fr.flip_timing(run, inc), 'stalls': fr.stalls(run, inc), 'pre': fr.pre_window(run, inc),
                    'ws_sample': fr.sample_hot(run, 'post/ws.sample'),
                    'front_sample': fr.sample_hot(run, 'post/front.sample'),
                    'metal': fr.metal_lines(run, inc), 'processes': (procs or {}).get('top')},
        'frames': frames,
        'checks': fr.evaluate_checks(run, cfg['checks']),
        'unread': unread(handoff),
        'phase_b_complete': 'end_utc' in handoff,
        'probes': inc.get('probes', []),
    }


def fmt_stats(s):
    if not s:
        return 'none'
    return f'n {s["n"]}, median {s["median"]:.2f}, p99 {s["p99"]:.2f}, max {s["max"]:.2f} ms'


def issue_md(p):
    """The issue draft (docs/field-reports.md "Filing"): ## Problem with the owner's words and an acceptance
    placeholder, ## Findings with the readings."""
    inc, ident, red = p['incident'], p['identity'], p['reduced']
    when = time.strftime('%Y-%m-%d %H:%M', time.localtime(inc['t'])) if inc.get('t') else '?'
    cat = inc.get('category') or 'other'
    out = ['## Problem', '']
    note = clean(inc.get('note') or '')
    if inc.get('trigger', 'owner') == 'owner':
        out.append(f'The owner, {when} ({inc.get("via")}): "{note}"' if note else
                   f'The owner marked a problem at {when} ({inc.get("via")}) without a note.')
    else:
        out.append(f'Automatic trigger `{p["signature"]}`, {when} ({inc.get("via")}): "{note}"' if note else
                   f'Automatic trigger `{p["signature"]}` at {when} ({inc.get("via")}).')
    out.append(f'Category {inc.get("category") or "none"}; occurrences so far: {inc.get("occurrences") or 1}.')
    out += ['', f'Acceptance: {ACCEPTANCE[cat]}.', '', '## Findings', '']
    out.append(f'- Run `surface:runs/{p["run"]}`, mark tick {inc.get("tick")} (boot {inc.get("boot")}), '
               f'snap_ms {inc.get("snap_ms")}, recorder {inc.get("recorder")}'
               + ('' if p['phase_b_complete'] else '; phase B had not finished when this draft was made') + '.')
    ba = ident.get('boot_args')
    ba_text = ('equal to `config/everyday-args.txt`' if ba and ba['equal'] else
               f'against everyday: added `{" ".join(ba["added"]) or "-"}`, missing `{" ".join(ba["missing"]) or "-"}`'
               if ba else 'could not be read (no boot record)')
    out.append(f'- Identity: clone `{(ident.get("clone_head") or "?")[:8]}`{" (dirty)" if ident.get("clone_dirty") else ""}, '
               f'OS {ident.get("os_build") or "?"}, boot-args {ba_text}.')
    for cid, row in ident.get('components', {}).items():
        loaded = ', '.join(f'{b} {s}' for b, s in row.get('loaded', {}).items())
        out.append(f'  - `{cid}`: {row.get("build")}' + (f'; {loaded}' if loaded else ''))
    out.append(f'- Metal plugin: {ident.get("metal_plugin") or "could not be read"}; shader store: '
               f'{json.dumps(ident.get("shader_store")) if ident.get("shader_store") else "could not be read"}.')
    out.append(f'- At the mark: power source {ident.get("power_source") or "?"}, GT act {ident.get("gt_act_mhz")} MHz, '
               f'thermal cap {ident.get("thermal_cap")}, cover connected {ident.get("cover")}, display '
               f'{json.dumps(ident.get("display")) if ident.get("display") else "could not be read"}.')
    links = ident.get('links', {})
    out.append(f'- Links: Wi-Fi {json.dumps(links.get("wifi") or None)}, Bluetooth {json.dumps(links.get("bluetooth") or None)}.')
    fl = red.get('flips')
    if fl and 'error' not in fl:
        out.append(f'- Flips (kernel ring, read before any probe): {fl["samples"]} samples reaching '
                   f'{fl.get("span_before_mark_s")} s before the mark; intervals 10 s before: '
                   f'{fmt_stats(fl.get("interval_ms_before"))}; 2 s after: {fmt_stats(fl.get("interval_ms_after"))}.')
        for phase, r in sorted((fl.get('phases') or {}).items()):
            parts = ', '.join(f'{k} {v["p99"]:.2f}' for k, v in (r.get('parts') or {}).items() if v)
            out.append(f'  - {phase}: {r.get("flips")} flips, total {fmt_stats(r.get("total"))}; part p99 (ms): {parts or "-"}')
    elif fl:
        out.append(f'- Flips: {fl["error"]}.')
    pre = red.get('pre')
    if pre and 'error' not in pre:
        dash = lambda v: '-' if v is None else str(v)
        out.append(f'- Window before the mark (recorder, 1 Hz): {pre["samples"]} samples over {pre["span_s"]} s, '
                   f'largest gap {dash(pre["max_gap_s"])} s; one row per {pre["bucket_s"]} s:')
        out += ['', '| s before | GT MHz mean/max | RC6 % | load % per core | busy MHz per core | VM pressure |',
                '|---|---|---|---|---|---|']
        out += [f'| {r["from_s"]}..{r["to_s"]} | {dash(r["gt_mhz"])}/{dash(r["gt_max"])} | {dash(r["rc6_pct"])} | '
                f'{" ".join(map(dash, r["load_pct"])) or "-"} | {" ".join(map(dash, r["mhz"])) or "-"} | {dash(r["mp"])} |'
                for r in pre['rows']]
        out.append('')
    elif pre:
        out.append(f'- Window before the mark: {pre["error"]}.')
    st = red.get('stalls')
    if st and 'error' not in st:
        out.append(f'- Stalls in this boot (stall.log): {len(st["stalls"])}' +
                   ''.join(f'; {s.get("gap_ms")} ms at {s.get("from_s"):.1f} s ({s.get("stage")})'
                           for s in st['stalls'][-3:] if s.get('from_s') is not None) + '.')
    for name in ('ws_sample', 'front_sample'):
        s = red.get(name)
        if s:
            hot = '; '.join(f'{f["function"]} ({f["module"]}) {f["percent"]} %' for f in s['hot'][-5:])
            out.append(f'- {"WindowServer" if name == "ws_sample" else "Frontmost app"} sample, {s["samples"]} samples, '
                       f'row {json.dumps(s["row"])}: {hot}.')
    if red.get('metal'):
        out.append('- Metal plugin lines around the mark:')
        out += [f'  - `{l.strip()[:200]}`' for l in red['metal'][-6:]]
    for rel, fr_ in p.get('frames', {}).items():
        for f in fr_['frames'][:8]:
            out.append(f'  - {rel}: `{f["symbol"]}` -> `{f["source"] or "no line"}`')
        if fr_['no_matching_build']:
            out.append(f'  - {rel}: no build with a matching UUID for {", ".join(fr_["no_matching_build"])}.')
    if red.get('processes'):
        out.append('- Busiest processes in the second after the mark: ' +
                   ', '.join(f'{x["name"]} {x["cpu_ms"]} ms' for x in red['processes'][:8]) + '.')
    out.append('- On-the-spot checks (all reported, normal ones included):')
    out += [f'  - {c["what"]}: {c["value"] if c["value"] is not None else "-"} (normal `{c["normal"] or "empty"}`): '
            f'{c["state"]}' for c in p['checks']]
    if p['unread']:
        out.append('- Could not be read: ' + ', '.join(f'`{u["id"]}` ({u["status"].split(":", 1)[-1]})'
                                                     for u in p['unread']) + '.')
    out.append('- Probes active: ' + (', '.join(f'`{x}`' for x in p['probes']) or 'none') +
               '; timing above comes from rings frozen before any probe started.')
    tag = release_tag_from_run(p['run'], inc, fallback=True)
    if tag:
        out.append(f'- Bundle: `{tag}/{p["run"]}.tar.gz` (`python3 -I tools/bigsurf.py field pull {p["run"]}`).')
    out.append(fr.occurrence_line(p['signature'], inc.get('occurrences') or 1, p['run']))
    return '\n'.join(out) + '\n'


def resolve_run(name, runs=RUNS):
    p = Path(name)
    if p.is_dir():
        return p
    if (Path(runs) / name).is_dir():
        return Path(runs) / name
    raise SystemExit(f'field: no run {name} (looked under {runs})')


def write_packet(run, field_dir=FIELD_DIR):
    priv = private_config()
    p = fr.redact(packet(run, field_dir), priv['salt'], priv.get('redact', 'light'))
    (run / 'packet.json').write_text(json.dumps(p, indent=1, sort_keys=True) + '\n')
    (run / 'issue.md').write_text(issue_md(p))
    print(run / 'issue.md')
    return 0


# ---------------------------------------------------------------- filing (F5, #876)
#
# `field file RUN` and `field sync` (by hand only) turn a run into a roadmap issue under the repo's CLAUDE.md "Roadmap" rules. Every
# step that changes GitHub is recorded in the run's state.json when it finishes, so a pass killed at any point resumes
# without a second issue; writes are paced 4 s apart across passes (filing.json under the lock), a rate-limit error
# waits 5 minutes, at most 5 new issues are made a day, and a run that cannot reach GitHub stays in the outbox.

REPO = 'SForeKeeper/BigSurf'
PROJECT_NUMBER, PROJECT_OWNER = '2', 'SForeKeeper'
OUTBOX = FIELD_DIR / 'outbox'
LEDGER = 'filing.json'
DAILY_NEW = 5
WRITE_GAP_S = 4.0
RATE_WAIT_S = 300
RATE_RETRIES = 3
NOTE_WINDOW_S = 600          # the owner's note window (userspace/BigSurfField/Run.hpp kNoteWindowS)
PHASE_B_WAIT_S = 300         # an automatic run whose phase B never finished is filed after this
PRIORITY = {'owner': 'P1 next', 'automatic': 'P2 later'}
RATE_LIMIT = re.compile(r'rate limit|secondary rate|abuse detection|HTTP 429', re.I)
OFFLINE = re.compile(r'could not resolve|no such host|network is unreachable|connection refused|timed? ?out|'
                     r'dial tcp|error connecting to|connection reset|tls handshake', re.I)


class Offline(Exception):
    pass


class RateLimited(Exception):
    pass


class GhError(Exception):
    pass


def run_gh(argv, stdin=None):
    r = subprocess.run(argv, input=stdin, capture_output=True, text=True, timeout=120)
    return r.returncode, r.stdout, r.stderr


class Ledger:
    """filing.json in the field directory: the last write's time (pacing across passes), the runs that made a new
    issue each day (the daily cap) and, per signature, its issue and the occurrences counted into it."""

    def __init__(self, field_dir):
        self.path = Path(field_dir) / LEDGER
        try:
            self.data = json.loads(self.path.read_text())
        except (OSError, ValueError):
            self.data = {}
        self.data.setdefault('created', {})
        self.data.setdefault('signatures', {})

    def save(self):
        tmp = self.path.with_suffix('.tmp')
        tmp.write_text(json.dumps(self.data, indent=1, sort_keys=True) + '\n')
        os.replace(tmp, self.path)


class Gh:
    """`gh` with the pacing and error classes of the filing loop. `run(argv, stdin)` -> (rc, stdout, stderr)."""

    def __init__(self, ledger, run=run_gh, sleep=time.sleep, clock=time.time):
        self.ledger, self.run, self.sleep, self.clock = ledger, run, sleep, clock

    def call(self, args, write=False, stdin=None):
        if write:
            wait = self.ledger.data.get('last_write', 0) + WRITE_GAP_S - self.clock()
            if wait > 0:
                self.sleep(wait)
        rc, out, err = self.run(['gh'] + list(args), stdin)
        if write:
            self.ledger.data['last_write'] = self.clock()
            self.ledger.save()
        if rc:
            text = (err or out or '').strip()
            if RATE_LIMIT.search(text):
                raise RateLimited(text)
            if OFFLINE.search(text):
                raise Offline(text)
            raise GhError(f'gh {" ".join(args[:3])}: {text[:300]}')
        return out

    def json(self, args, write=False):
        return json.loads(self.call(args, write=write) or 'null')


def run_state(run):
    try:
        return json.loads((Path(run) / 'state.json').read_text())
    except (OSError, ValueError):
        return {}


def save_state(run, st):
    tmp = Path(run) / 'state.json.tmp'
    tmp.write_text(json.dumps(st, indent=1, sort_keys=True) + '\n')
    os.replace(tmp, Path(run) / 'state.json')


def issue_title(inc, sig):
    note = clean(inc.get('note') or '')
    when = time.strftime('%Y-%m-%d', time.localtime(inc['t'])) if inc.get('t') else '?'
    if note:
        short = note if len(note) <= 72 else note[:71].rstrip() + '…'
        return f'Field {inc.get("category") or "mark"}: {short} ({when})'
    return f'Field {sig}: {"owner mark" if inc.get("trigger", "owner") == "owner" else "automatic trigger"} ({when})'


FLIPS_LINE = re.compile(r'^- Flips \(kernel ring.*?2 s after: n \d+, median [\d.]+, p99 ([\d.]+)', re.M)


def worse_flips(body, draft):
    """`body` with its Flips block (the line and its indented phase rows) replaced by the draft's when the draft's
    p99 flip interval in the 2 s after the mark is higher; otherwise unchanged."""
    new = FLIPS_LINE.search(draft)
    if not new:
        return body
    old = FLIPS_LINE.search(body)
    if old and float(old.group(1)) >= float(new.group(1)):
        return body

    def block(text, m):
        end = text.find('\n', m.start())
        end = len(text) if end < 0 else end + 1
        while text.startswith('  - ', end):
            nxt = text.find('\n', end)
            end = len(text) if nxt < 0 else nxt + 1
        return m.start(), end
    ns, ne = block(draft, new)
    if not old:
        return body
    os_, oe = block(body, old)
    return body[:os_] + draft[ns:ne] + body[oe:]


COMPACT_BUNDLE_MAX_BYTES = 2 << 20
FULL_BUNDLE_MAX_BYTES = 20 << 20
BUNDLE_REQUEST_RE = re.compile(r'field-request:\s*[^\n]*\bset=bundle\b', re.I)
RELEASE_NOT_FOUND = re.compile(r'release not found|not found|HTTP 404', re.I)


def read_evidence_repo(private_path=None):
    """Reads optional `evidence_repo` from private/field.json without creating the file; defaults to REPO."""
    p = Path(private_path) if private_path is not None else PRIVATE
    try:
        data = json.loads(p.read_text())
    except (OSError, ValueError):
        return REPO
    return data.get('evidence_repo') or REPO


def release_tag_from_run(run_name, inc=None, fallback=False):
    """Monthly prerelease tag `field-YYYY-MM` derived deterministically from a field run name."""
    m = re.match(r'^field-(\d{4})(\d{2})\d{2}-', str(run_name))
    if m:
        return f'field-{m.group(1)}-{m.group(2)}'
    if inc and inc.get('t'):
        return time.strftime('field-%Y-%m', time.gmtime(inc['t']))
    if fallback:
        return None
    raise ValueError(f'cannot determine field-YYYY-MM release tag from run name {run_name!r}')


def wants_full_bundle(run, issue_body=''):
    """True when `field-request: set=bundle` appears in the run metadata, field-request.txt, or issue body."""
    texts = [issue_body or '']
    run = Path(run)
    for rel in ('field-request.txt', 'note.json', 'incident.json', 'packet.json'):
        t = fr.read_text(run, rel)
        if t:
            texts.append(t)
    return any(BUNDLE_REQUEST_RE.search(t) for t in texts)


def summarize_window_dir(run):
    """Compact `window/summary.json` matching userspace/BigSurfField/Bundle.hpp summarize_window."""
    run = Path(run)
    sources = []
    for rel in ('pre/window-1hz.jsonl', 'pre/window-5s.jsonl', 'pre/window-24h.jsonl'):
        t = fr.read_text(run, rel, 8 << 20)
        if t:
            sources.append((rel, t))
    prev_dir = run / 'prev'
    prev_segs = 0
    if prev_dir.is_dir():
        for p in sorted(prev_dir.iterdir()):
            if p.is_file():
                if p.name.endswith('.seg'):
                    prev_segs += 1
                t = fr.read_text(run, f'prev/{p.name}', 8 << 20)
                if t:
                    sources.append((f'prev/{p.name}', t))

    n_1hz = n_5s = n_24h = 0
    t_first = t_last = None
    gt_vals, rc6_vals = [], []
    mp_max = None
    counters = {}
    for _, text in sources:
        for obj in fr.jsonl(text):
            k = obj.get('k')
            if k not in ('s', 'c', 'm'):
                continue
            t = obj.get('t')
            if isinstance(t, (int, float)):
                t_first = t if t_first is None or t < t_first else t_first
                t_last = t if t_last is None or t > t_last else t_last
            if k == 's':
                n_1hz += 1
                gt = obj.get('gt')
                if isinstance(gt, list) and gt and isinstance(gt[0], (int, float)) and gt[0] >= 0:
                    gt_vals.append(gt[0])
                rc6 = obj.get('rc6')
                if isinstance(rc6, list) and rc6 and isinstance(rc6[0], (int, float)) and rc6[0] >= 0:
                    rc6_vals.append(rc6[0])
                mp = obj.get('mp')
                if isinstance(mp, (int, float)):
                    mp_max = int(mp) if mp_max is None or int(mp) > mp_max else mp_max
            elif k == 'c':
                n_5s += 1
                d = obj.get('d')
                if isinstance(d, dict):
                    for ck, cv in d.items():
                        if isinstance(cv, (int, float)) and cv >= 0:
                            counters[ck] = counters.get(ck, 0) + int(cv)
            elif k == 'm':
                n_24h += 1

    out = {'v': 1, 'samples_1hz': n_1hz, 'samples_5s': n_5s, 'samples_24h': n_24h,
           'prev_segments': prev_segs, 'counters': {k: counters[k] for k in sorted(counters)}}
    if t_first is not None and t_last is not None:
        out['t_first'] = t_first
        out['t_last'] = t_last
        out['span_s'] = max(0.0, t_last - t_first)
    if gt_vals:
        out['gt_mhz_min'] = min(gt_vals)
        out['gt_mhz_mean'] = round(sum(gt_vals) / len(gt_vals), 1)
        out['gt_mhz_max'] = max(gt_vals)
    if rc6_vals:
        out['rc6_permille_mean'] = round(sum(rc6_vals) / len(rc6_vals), 1)
    if mp_max is not None:
        out['mp_max'] = mp_max
    return (json.dumps(out, separators=(',', ':'), sort_keys=False) + '\n').encode()


def trim_bsxf_oldest(raw, max_bytes):
    """Keeps BSXF v1 header (`recorded` intact) and as many newest samples as fit in `max_bytes`."""
    if len(raw) <= max_bytes or len(raw) < 32 or raw[:4] != b'BSXF':
        return raw
    _, ver, hb, sb, count, _, _ = struct.unpack_from('<4s5IQ', raw)
    if ver != 1 or hb < 32 or sb < 32 or hb + sb * count > len(raw) or max_bytes < hb:
        return raw
    keep = min(count, (max_bytes - hb) // sb)
    drop = count - keep
    hdr = bytearray(raw[:hb])
    struct.pack_into('<I', hdr, 16, keep)
    return bytes(hdr) + raw[hb + sb * drop:hb + sb * count]


def _bundle_priority(rel, full):
    if rel == 'bundle.tar.gz' or rel.lower().endswith('.tmp'):
        return -1
    if rel in ('incident.json', 'note.json', 'packet.json', 'FINAL-handoff.json', 'issue.md', 'state.json',
               'window/summary.json', 'snap/panic.log', 'field-request.txt'):
        return 0
    if rel in ('snap/flips.bin', 'snap/flip-heads.bin', 'snap/xe-log.txt', 'snap/sched-stats.bin',
               'snap/sched-policy.bin', 'snap/sched-status.txt', 'snap/sched-guard.txt',
               'post/ws.sample', 'post/front.sample', 'post/schedd-status.txt'):
        return 1
    if rel == 'post/log.txt' or rel.startswith('pre/') or rel.startswith('prev/'):
        return 4 if full else -1
    if rel in ('snap/vblanks.bin', 'snap/cursor-times.bin', 'snap/xe-uapi-stats.bin'):
        return 3
    if rel.startswith(('snap/', 'post/')):
        return 2
    return -1


def _pack_tar_gz_bytes(entries):
    buf = io.BytesIO()
    with gzip.GzipFile(fileobj=buf, mode='wb', compresslevel=6, mtime=0) as gz:
        with tarfile.open(fileobj=gz, mode='w', format=tarfile.USTAR_FORMAT) as tf:
            for rel in sorted(entries):
                data = entries[rel]
                ti = tarfile.TarInfo(rel)
                ti.size = len(data)
                ti.mode = 0o644
                ti.uid = 0
                ti.gid = 0
                ti.uname = 'root'
                ti.gname = 'wheel'
                ti.mtime = 0
                tf.addfile(ti, io.BytesIO(data))
    return buf.getvalue()


def _tail_text_bytes(data, limit):
    if len(data) <= limit:
        return data
    chunk = data[-limit:]
    nl = chunk.find(b'\n')
    return chunk[nl + 1:] if 0 <= nl < len(chunk) - 1 else chunk


def _head_text_bytes(data, limit):
    if len(data) <= limit:
        return data
    nl = data.rfind(b'\n', 0, limit)
    return (data[:nl] + b'\n') if nl >= limit // 2 else data[:limit]


def pack_bundle(run, out_path, full=False, cap_bytes=None):
    """Packs `run` deterministically into `out_path` (.tar.gz) capped at <= 2 MiB (compact) or <= 20 MiB (full)."""
    run = Path(run)
    cap = cap_bytes if cap_bytes is not None else (FULL_BUNDLE_MAX_BYTES if full else COMPACT_BUNDLE_MAX_BYTES)
    entries = {}
    prios = {}

    def add_rel(rel, data):
        p = _bundle_priority(rel, full)
        if p >= 0:
            entries[rel] = data
            prios[rel] = p

    for child in sorted(run.iterdir()):
        if child.is_file():
            add_rel(child.name, child.read_bytes())
        elif child.is_dir() and child.name in ('snap', 'post', 'pre', 'prev'):
            for sub in sorted(child.iterdir()):
                if sub.is_file():
                    add_rel(f'{child.name}/{sub.name}', sub.read_bytes())

    if 'window/summary.json' not in entries:
        entries['window/summary.json'] = summarize_window_dir(run)
        prios['window/summary.json'] = 0

    tgz = _pack_tar_gz_bytes(entries)

    if len(tgz) > cap:
        for rel in list(entries):
            if prios[rel] >= 2 and rel.lower().endswith('.log') and len(entries[rel]) > 65536:
                entries[rel] = _tail_text_bytes(entries[rel], 65536)
        if full and 'post/log.txt' in entries and len(entries['post/log.txt']) > (4 << 20):
            entries['post/log.txt'] = _tail_text_bytes(entries['post/log.txt'], 4 << 20)
        tgz = _pack_tar_gz_bytes(entries)

    if len(tgz) > cap:
        for target_prio in (4, 3):
            keys = sorted((k for k, p in prios.items() if p == target_prio and k in entries),
                          key=lambda k: (-len(entries[k]), k))
            for k in keys:
                if len(tgz) <= cap:
                    break
                del entries[k]
                tgz = _pack_tar_gz_bytes(entries)

    if len(tgz) > cap:
        for lim in (128 << 10, 32 << 10, 8 << 10):
            if len(tgz) <= cap:
                break
            if 'snap/xe-log.txt' in entries:
                entries['snap/xe-log.txt'] = _tail_text_bytes(entries['snap/xe-log.txt'], lim)
            for s in ('post/ws.sample', 'post/front.sample'):
                if s in entries:
                    entries[s] = _head_text_bytes(entries[s], lim)
            for k in list(entries):
                if prios[k] == 2 and len(entries[k]) > lim:
                    entries[k] = _tail_text_bytes(entries[k], lim)
            tgz = _pack_tar_gz_bytes(entries)
        if len(tgz) > cap and 'snap/flips.bin' in entries:
            for lim in (128 << 10, 64 << 10, 16 << 10):
                if len(tgz) <= cap:
                    break
                entries['snap/flips.bin'] = trim_bsxf_oldest(entries['snap/flips.bin'], lim)
                tgz = _pack_tar_gz_bytes(entries)

    if len(tgz) > cap:
        for target_prio in (2, 1):
            while len(tgz) > cap:
                cand = [k for k, p in prios.items() if p == target_prio and k in entries]
                if not cand:
                    break
                victim = max(cand, key=lambda k: (len(entries[k]), k))
                del entries[victim]
                tgz = _pack_tar_gz_bytes(entries)

    if len(tgz) > cap:
        raise ValueError(f'bundle for {run.name} exceeds {cap} byte cap ({len(tgz)} bytes)')

    out_path = Path(out_path)
    out_path.parent.mkdir(parents=True, exist_ok=True)
    tmp = out_path.with_name(out_path.name + '.tmp')
    tmp.write_bytes(tgz)
    os.replace(tmp, out_path)
    return out_path


def upload_bundle(gh, run, tarball, repo):
    """Uploads `tarball` (`<run>.tar.gz`) to monthly prerelease `field-YYYY-MM` on `repo`."""
    run = Path(run)
    tarball = Path(tarball)
    tag = release_tag_from_run(run.name, fr.incident(run))
    try:
        gh.call(['release', 'view', tag, '-R', repo])
    except GhError as e:
        if not RELEASE_NOT_FOUND.search(str(e)):
            raise
        gh.call(['release', 'create', tag, '-R', repo, '--prerelease', '--title', tag,
                 '--notes', f'Field mode incident bundles ({tag}).'], write=True)
    gh.call(['release', 'upload', tag, str(tarball), '-R', repo, '--clobber'], write=True)
    return {'tag': tag, 'repo': repo, 'asset': tarball.name, 'bytes': tarball.stat().st_size}


def safe_extract_tar_gz(tarball, dest):
    """Extracts a bundle `.tar.gz` into `dest`, rejecting path traversal, symlinks, hardlinks, and device nodes."""
    dest = Path(dest).resolve()
    dest.mkdir(parents=True, exist_ok=True)
    with tarfile.open(tarball, 'r:gz') as tf:
        members = tf.getmembers()
        for m in members:
            if m.isdev() or m.isfifo() or m.issym() or m.islnk():
                raise ValueError(f'unsafe tar member {m.name!r}')
            p = PurePosixPath(m.name)
            if p.is_absolute() or '..' in p.parts:
                raise ValueError(f'unsafe tar path {m.name!r}')
            target = (dest / p).resolve()
            if target != dest and dest not in target.parents:
                raise ValueError(f'tar member escapes destination {m.name!r}')
        for m in members:
            if m.isdir():
                (dest / m.name).mkdir(parents=True, exist_ok=True)
            elif m.isreg():
                out = dest / m.name
                out.parent.mkdir(parents=True, exist_ok=True)
                src = tf.extractfile(m)
                if src is not None:
                    out.write_bytes(src.read())


def pull_bundle(run_name, output=None, repo=None, release=None, run_gh_fn=run_gh, private_path=None):
    """Downloads `<run>.tar.gz` from `field-YYYY-MM` via `gh release download` and extracts locally (zero SSH)."""
    name = str(run_name).strip()
    if name.endswith('.tar.gz'):
        name = name[:-7]
    if not name or '/' in name or '..' in name:
        raise SystemExit(f'field pull: invalid run name {run_name!r}')
    try:
        tag = release or release_tag_from_run(name)
    except ValueError as e:
        raise SystemExit(f'field pull: {e}')
    repo = repo or read_evidence_repo(private_path)
    dest = Path(output) if output is not None else (ROOT / 'private/field' / name)
    with tempfile.TemporaryDirectory() as td:
        rc, out, err = run_gh_fn(['gh', 'release', 'download', tag, '-R', repo, '-p', f'{name}.tar.gz',
                                   '-D', td, '--clobber'])
        if rc != 0:
            raise SystemExit(f'field pull: {(err or out).strip()}')
        tarball = Path(td) / f'{name}.tar.gz'
        if not tarball.is_file():
            found = sorted(Path(td).glob('*.tar.gz'))
            if len(found) != 1:
                raise SystemExit(f'field pull: expected {name}.tar.gz in {td}')
            tarball = found[0]
        safe_extract_tar_gz(tarball, dest)
    print(dest)
    return 0


class Filer:
    """One run to one issue. `file(run)` returns 'filed', 'updated' or 'waiting: <why>'; raises Offline."""

    def __init__(self, gh, ledger, config=None, now=time.time, packet=None, after_step=None, evidence=None,
                 field_dir=FIELD_DIR, private_path=PRIVATE):
        self.gh, self.ledger = gh, ledger
        self.config = config or load_config()
        self.now = now
        self.field_dir = Path(field_dir)
        self.private_path = Path(private_path)
        self.packet = packet or (lambda run: write_packet(run, field_dir=self.field_dir))
        self.after_step = after_step or (lambda name: None)
        self.evidence = evidence if evidence is not None else self.default_evidence
        self._project = None

    def default_evidence(self, run, issue_number, issue_body=''):
        """Packs `<= 2 MiB` compact (or `<= 20 MiB` on `field-request: set=bundle`) bundle and uploads it."""
        run = Path(run)
        full = wants_full_bundle(run, issue_body)
        tarball = self.field_dir / 'outbox' / f'{run.name}.tar.gz'
        pack_bundle(run, tarball, full=full)
        run_tgz = run / 'bundle.tar.gz'
        tmp = run / 'bundle.tar.gz.tmp'
        tmp.write_bytes(tarball.read_bytes())
        os.replace(tmp, run_tgz)
        return upload_bundle(self.gh, run, tarball, read_evidence_repo(self.private_path))

    def _run_evidence(self, run, number, issue_body=''):
        import inspect
        try:
            sig = inspect.signature(self.evidence)
            if len(sig.parameters) >= 3:
                return self.evidence(run, number, issue_body)
        except (TypeError, ValueError):
            pass
        return self.evidence(run, number)

    def today(self):
        return time.strftime('%Y-%m-%d', time.localtime(self.now()))

    def step(self, run, st, name, fn):
        """Runs `fn` once for this run: its value is recorded under steps[name]; a rate-limit error waits and
        retries the same step."""
        steps = st.setdefault('steps', {})
        if name in steps:
            return steps[name]
        value = self.retry(fn)
        steps[name] = value
        save_state(run, st)
        self.after_step(name)
        return value

    def retry(self, fn):
        for attempt in range(RATE_RETRIES + 1):
            try:
                return fn()
            except RateLimited:
                if attempt == RATE_RETRIES:
                    raise
                self.gh.sleep(RATE_WAIT_S)

    # -- reads
    def project(self):
        if self._project is None:
            pid = self.gh.json(['project', 'view', PROJECT_NUMBER, '--owner', PROJECT_OWNER, '--format', 'json'])['id']
            fields = self.gh.json(['project', 'field-list', PROJECT_NUMBER, '--owner', PROJECT_OWNER, '--format', 'json'])
            self._project = {'id': pid, 'fields': {f['name']: {'id': f['id'], 'options': {o['name']: o['id'] for o in
                                                                                         f.get('options', [])}}
                                                   for f in fields['fields']}}
        return self._project

    def signature_issues(self, sig):
        found = self.gh.json(['issue', 'list', '-R', REPO, '--state', 'open', '--search', '"Field signature" in:body',
                              '--limit', '200', '--json', 'number,title,body'])
        return sorted((i for i in found or [] if any(m.group(1) == sig for m in fr.OCCURRENCE.finditer(i['body'] or ''))),
                      key=lambda i: i['number'])

    def own_issue(self, title, run):
        recent = self.gh.json(['api', f'repos/{REPO}/issues?state=open&sort=created&direction=desc&per_page=50'])
        for i in recent or []:
            if i.get('title') == title and f'surface:runs/{run}' in (i.get('body') or '') and 'pull_request' not in i:
                return i['number']
        return None

    def body(self, number):
        return self.gh.json(['issue', 'view', str(number), '-R', REPO, '--json', 'body'])['body']

    def plan(self, run, inc):
        """Lane, Area, Priority, parent and milestone of a new issue."""
        cat = inc.get('category') or 'other'
        row = self.config['categories'].get(cat) or self.config['categories']['other']
        owner = inc.get('trigger', 'owner') == 'owner'
        parent, lane, area = row.get('parent'), row.get('lane'), row.get('area')
        readout = inc.get('readout')
        if not owner and readout:
            handoff = fr.read_json(run, 'FINAL-handoff.json') or {}
            case = next((c for c in handoff.get('cases', []) if c.get('id') == readout), None)
            m = re.fullmatch(r'#(\d+)', (case or {}).get('issue') or '')
            if m:
                parent = int(m.group(1))
                inherited = self.parent_fields(parent)
                lane, area = inherited.get('Lane') or lane, inherited.get('Area') or area
        if parent is None:
            lane = 'Backlog'
        milestone = None
        if parent is not None:
            ms = self.gh.json(['api', f'repos/{REPO}/issues/{parent}']).get('milestone')
            open_ms = {m['number'] for m in self.gh.json(['api', f'repos/{REPO}/milestones?state=open']) or []}
            if ms and ms.get('state') == 'open' and ms.get('number') in open_ms:
                milestone = ms['title']
        return {'lane': lane, 'area': area, 'priority': PRIORITY['owner' if owner else 'automatic'], 'status': 'Todo',
                'parent': parent, 'milestone': milestone}

    def parent_fields(self, number):
        q = ('query($n:Int!){repository(owner:"%s",name:"%s"){issue(number:$n){projectItems(first:10){nodes{'
             'project{number} fieldValues(first:20){nodes{... on ProjectV2ItemFieldSingleSelectValue{name '
             'field{... on ProjectV2SingleSelectField{name}}}}}}}}}}') % tuple(REPO.split('/'))
        data = self.gh.json(['api', 'graphql', '-f', f'query={q}', '-F', f'n={number}'])
        out = {}
        for item in ((((data or {}).get('data') or {}).get('repository') or {}).get('issue') or {}).get(
                'projectItems', {}).get('nodes', []):
            if str(item.get('project', {}).get('number')) != PROJECT_NUMBER:
                continue
            for v in item.get('fieldValues', {}).get('nodes', []):
                if v and v.get('field', {}).get('name') and v.get('name'):
                    out[v['field']['name']] = v['name']
        return out

    # -- the run
    def ready(self, inc, run):
        if inc.get('trigger', 'owner') == 'owner':
            left = (inc.get('t') or 0) + NOTE_WINDOW_S - self.now()
            return None if left <= 0 else f'the owner\'s note window is open for {int(left) + 1} s'
        handoff = fr.read_json(run, 'FINAL-handoff.json') or {}
        if handoff.get('end_utc') or self.now() >= (inc.get('t') or 0) + PHASE_B_WAIT_S:
            return None
        return 'phase B has not finished'

    def file(self, run):
        run = Path(run)
        st = run_state(run)
        if st.get('done'):
            return st['done']
        inc = fr.incident(run)
        why = self.ready(inc, run)
        if why:
            return 'waiting: ' + why
        self.step(run, st, 'packet', lambda: self.packet(run) and None)
        inc = fr.incident(run)
        packet_json = fr.read_json(run, 'packet.json') or {}
        sig = packet_json.get('signature') or inc.get('signature') or 'owner:none'
        st['signature'] = sig
        found = self.step(run, st, 'search', lambda: self.search(sig, run))
        if found.get('hit'):
            result = self.update(run, st, inc, sig, found['hit'])
        else:
            result = self.create(run, st, inc, sig, found.get('own'))
        if not result.startswith('waiting'):
            st['done'] = result
            save_state(run, st)
        return result

    def search(self, sig, run):
        for i in self.signature_issues(sig):
            if f'surface:runs/{run.name}`' in (i['body'] or ''):
                return {'hit': None, 'own': i['number']}   # this run's own issue, made by a pass that was cut off
            return {'hit': i['number']}
        return {'hit': None}

    def update(self, run, st, inc, sig, number):
        entry = self.ledger.data['signatures'].get(sig)
        if not entry or entry.get('issue') != number:
            m = re.search(r'occurrences: (\d+)', next((l for l in self.retry(lambda: self.body(number)).splitlines()
                                                       if fr.OCCURRENCE.match(l) and f'`{sig}`' in l), ''))
            entry = {'issue': number, 'base': int(m.group(1)) if m else 1, 'runs': {}, 'edited_day': None, 'covered': []}
            self.ledger.data['signatures'][sig] = entry
        if run.name not in entry['runs']:
            entry['runs'][run.name] = int(inc.get('occurrences') or 1)
            self.ledger.save()
        st['issue'] = number
        if run.name in entry['covered']:
            return 'updated'
        if entry.get('edited_day') == self.today():
            save_state(run, st)
            return f'waiting: #{number} was edited for {sig} today'
        body = self.retry(lambda: self.body(number))   # re-read right before the edit; only our two parts change
        count = entry['base'] + sum(entry['runs'].values())
        draft = (run / 'issue.md').read_text() if (run / 'issue.md').is_file() else ''

        def do_edit():
            new = worse_flips(fr.edit_occurrence(body, sig, count, run.name), draft)
            if new != body:
                self.gh.call(['issue', 'edit', str(number), '-R', REPO, '--body-file', '-'], write=True,
                             stdin=new)
            return new
        edited_body = self.step(run, st, 'edited', do_edit)
        self.step(run, st, 'evidence', lambda: self._run_evidence(run, number, edited_body))
        entry['edited_day'] = self.today()
        entry['covered'] = sorted(entry['runs'])
        self.ledger.save()
        return 'updated'

    def create(self, run, st, inc, sig, own):
        steps = st.setdefault('steps', {})
        day = self.ledger.data['created'].setdefault(self.today(), [])
        if 'created' not in steps and not own and run.name not in day and len(day) >= DAILY_NEW:
            return f'waiting: {DAILY_NEW} new issues filed today'
        title = issue_title(inc, sig)
        body = (run / 'issue.md').read_text()

        def create_issue():
            if own:
                return own
            found = self.own_issue(title, run.name)
            if found:
                return found
            if run.name not in day:
                day.append(run.name)
                self.ledger.save()
            out = self.gh.call(['issue', 'create', '-R', REPO, '--title', title, '--body-file', '-'], write=True,
                               stdin=body)
            m = re.search(r'/issues/(\d+)', out)
            if not m:
                raise GhError('gh issue create printed no issue URL: ' + out[:200])
            return int(m.group(1))
        number = self.step(run, st, 'created', create_issue)
        st['issue'] = number
        save_state(run, st)
        plan = self.step(run, st, 'plan', lambda: self.plan(run, inc))
        url = f'https://github.com/{REPO}/issues/{number}'
        item = self.step(run, st, 'item', lambda: self.gh.json(
            ['project', 'item-add', PROJECT_NUMBER, '--owner', PROJECT_OWNER, '--url', url, '--format', 'json'],
            write=True)['id'])
        for field in ('Lane', 'Area', 'Priority', 'Status'):
            value = plan[field.lower()]
            if not value:
                continue
            def edit(field=field, value=value):
                p = self.project()
                f = p['fields'][field]
                self.gh.call(['project', 'item-edit', '--id', item, '--project-id', p['id'], '--field-id', f['id'],
                              '--single-select-option-id', f['options'][value]], write=True)
                return value
            self.step(run, st, 'field:' + field, edit)
        if plan['parent']:
            def parent():
                sub_id = self.gh.json(['api', f'repos/{REPO}/issues/{number}'])['id']
                self.gh.call(['api', '-X', 'POST', f'repos/{REPO}/issues/{plan["parent"]}/sub_issues',
                              '-F', f'sub_issue_id={sub_id}'], write=True)
                return plan['parent']
            self.step(run, st, 'parent', parent)
        if plan['milestone']:
            def milestone():
                self.gh.call(['issue', 'edit', str(number), '-R', REPO, '--milestone', plan['milestone']], write=True)
                return plan['milestone']
            self.step(run, st, 'milestone', milestone)
        self.step(run, st, 'evidence', lambda: self._run_evidence(run, number, body))
        self.ledger.data['signatures'][sig] = {'issue': number, 'base': 0,
                                               'runs': {run.name: int(inc.get('occurrences') or 1)},
                                               'edited_day': None, 'covered': [run.name]}
        self.ledger.save()
        return 'filed'


class Locked(Exception):
    pass


def filing_lock(field_dir):
    """One filing pass at a time (the LaunchAgent and a device-agent session); raises Locked when one runs."""
    import fcntl
    fd = os.open(Path(field_dir) / 'filing.lock', os.O_RDWR | os.O_CREAT, 0o644)
    try:
        fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
    except OSError:
        os.close(fd)
        raise Locked()
    return fd


def sync(runs=RUNS, field_dir=FIELD_DIR, make_filer=None, only=None):
    """Files the outbox, oldest first (or the one run `only`). A finished run leaves the outbox; a waiting one
    stays; GitHub unreachable stops the pass with the queue intact."""
    field_dir = Path(field_dir)
    outbox = field_dir / 'outbox'
    field_dir.mkdir(parents=True, exist_ok=True)
    try:
        lock = filing_lock(field_dir)
    except Locked:
        print('field sync: another filing pass is running')
        return 0
    try:
        ledger = Ledger(field_dir)
        filer = make_filer(ledger) if make_filer else Filer(Gh(ledger), ledger, field_dir=field_dir)
        if only is not None:
            entries = [Path(only)]
        else:
            raw = sorted((e for e in outbox.iterdir() if e.is_file() and not e.name.endswith('.tmp')),
                         key=lambda e: (e.stat().st_mtime, e.name)) if outbox.is_dir() else []
            seen = set()
            entries = []
            for e in raw:
                name = e.name[:-7] if e.name.endswith('.tar.gz') else e.name
                if name in seen:
                    continue
                seen.add(name)
                entries.append(Path(runs) / name)
        rc = 0
        for run in entries:
            box = outbox / run.name
            box_tgz = outbox / f'{run.name}.tar.gz'
            if not run.is_dir():
                print(f'field sync: {run.name}: no run directory; dropped from the outbox')
                box.unlink(missing_ok=True)
                box_tgz.unlink(missing_ok=True)
                continue
            try:
                result = filer.file(run)
            except Offline as x:
                print(f'field sync: GitHub unreachable ({str(x)[:120]}); {run.name} and the rest stay queued')
                return 0
            except (GhError, RateLimited, OSError, ValueError, KeyError) as x:
                st = run_state(run)
                st['last_error'] = f'{type(x).__name__}: {str(x)[:300]}'
                save_state(run, st)
                print(f'field sync: {run.name}: {st["last_error"]}; stays queued')
                rc = 1
                continue
            issue = run_state(run).get('issue')
            print(f'field sync: {run.name}: {result}' + (f' (#{issue})' if issue else ''))
            if not result.startswith('waiting'):
                box.unlink(missing_ok=True)
                box_tgz.unlink(missing_ok=True)
        return rc
    finally:
        os.close(lock)


# ---------------------------------------------------------------- uninstall

def uninstall_script(prefix=''):
    """Root shell lines that stop and remove bigsurf-field and bring org.bigsurf.stall back (its plist stayed when
    the field recorder replaced it; tools/provision.py files_script disabled the job)."""
    plist = f'{prefix}/Library/LaunchDaemons/org.bigsurf.field.plist'
    stall = f'{prefix}/Library/LaunchDaemons/org.bigsurf.stall.plist'
    return ['set -e',
            *load_provision().retire_sync_agent(prefix),
            'launchctl bootout system/org.bigsurf.field 2>/dev/null || true',
            'for _w in 1 2 3 4 5 6 7 8 9 10; do launchctl print system/org.bigsurf.field >/dev/null 2>&1 || break; '
            'sleep 0.5; done',
            f'rm -f {plist} {prefix}/usr/local/libexec/bigsurf-field {prefix}/usr/local/bin/bigsurf-field',
            'launchctl enable system/org.bigsurf.stall',
            f'if [ -f {stall} ]; then launchctl print system/org.bigsurf.stall >/dev/null 2>&1 || '
            f'launchctl bootstrap system {stall}; fi']


def load_provision():
    import importlib.util
    spec = importlib.util.spec_from_file_location('bigsurf_provision', ROOT / 'tools/provision.py')
    provision = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(provision)
    return provision


def uninstall(holder):
    provision = load_provision()
    access = json.loads((ROOT / 'private/surface-access.json').read_text())
    rc, out = provision.Host(access['host'], access['password']).remote('; '.join(uninstall_script()), sudo=True)
    print(out.strip())
    if rc:
        raise SystemExit(f'field: uninstall exited {rc}')
    try:
        state = json.loads(INSTALLS.read_text())
    except (OSError, ValueError):
        state = {}
    if state.pop('field', None) is not None:   # later provision manifests no longer carry the field build
        INSTALLS.write_text(json.dumps(state, indent=2, sort_keys=True) + '\n')
    print(f'field: removed; org.bigsurf.stall restored (lease holder {holder})')
    return 0


def parse_since(value):
    """Parse --since duration (days as a number, or <n>d/h/m/s) into positive days."""
    if isinstance(value, (int, float)) and not isinstance(value, bool):
        days = float(value)
    else:
        m = re.fullmatch(r'\s*(\d+(?:\.\d+)?)\s*([dhms]?)\s*', str(value).lower())
        if not m:
            raise ValueError(f'invalid --since duration {value!r}; expected DAYS or <n>d/h/m/s')
        scale = {'': 1.0, 'd': 1.0, 'h': 1.0 / 24.0, 'm': 1.0 / 1440.0, 's': 1.0 / 86400.0}[m.group(2)]
        days = float(m.group(1)) * scale
    if not (days > 0) or days != days or days == float('inf'):
        raise ValueError(f'--since must be positive, got {value!r}')
    return int(days) if days.is_integer() else days


def _parse_since_arg(value):
    try:
        return parse_since(value)
    except ValueError as e:
        raise argparse.ArgumentTypeError(str(e))


# The memory-growth keys of a telemetry sample (Telemetry.hpp TelemetryState::sample, #1055), in print order, with
# the column heading each gets. Byte counts are whole MiB.
MEM_KEYS = (('ws_pid', 'ws_pid'), ('ws_mb', 'ws_mb'), ('ws_max_mb', 'ws_max'), ('xe_bo', 'bo'), ('xe_bo_mb', 'bo_mb'),
            ('xe_ttm_mb', 'ttm_mb'), ('xe_pool_mb', 'pool_mb'), ('xe_umap_mb', 'umap_mb'),
            ('xe_kmalloc_mb', 'kmal_mb'), ('xe_files', 'files'), ('free_mb', 'free_mb'), ('vm_pressure', 'pr'),
            ('disp', 'disp'))
MEM_GROWTH = ('ws_mb', 'xe_bo_mb', 'xe_ttm_mb', 'xe_pool_mb', 'xe_umap_mb')


def mem_trend(since_days, telemetry_dir=FIELD_DIR / 'telemetry', every=1, now=None, out=sys.stdout):
    """Print the memory-growth keys of the last `since_days` of telemetry, one row per sample that has any of them
    (every `every`-th, and always the last of a WindowServer lifetime), then per WindowServer lifetime the first and
    last value of each MEM_GROWTH key and its change per hour. A lifetime ends at a recorder boot line or a new
    ws_pid; a sample's `up` falling back also starts a new one (a boot whose boot line was lost)."""
    now = time.time() if now is None else now
    since_t = now - parse_since(since_days) * 86400
    paths = fr.telemetry_files(Path(telemetry_dir), time.strftime('%Y-%m-%d', time.localtime(since_t - 86400)))
    if not paths:
        print(f'field mem: no telemetry files in {telemetry_dir}', file=sys.stderr)
        return 1
    print('time         up_h  ' + ' '.join(f'{h:>7}' for _, h in MEM_KEYS), file=out)
    lives, cur, last_up, n, held = [], None, None, 0, None

    def row(v):
        cells = ' '.join(f'{v[k]:>7}' if k in v else f'{"-":>7}' for k, _ in MEM_KEYS)
        return f'{time.strftime("%m-%d %H:%M", time.localtime(v["t"]))} {v.get("up", 0) / 3600:5.1f}  {cells}'

    def close():
        nonlocal cur, held
        if held is not None:
            print(row(held), file=out)
            held = None
        if cur and cur['last'] is not cur['first']:
            lives.append(cur)
        cur = None

    for v in fr.read_telemetry(paths):
        t = v.get('t')
        if not isinstance(t, (int, float)) or t < since_t:
            continue
        if v.get('ev') == 'boot':
            close()
            print(f'-- {time.strftime("%m-%d %H:%M:%S", time.localtime(t))} recorder start, boot {v.get("boot", "?")}',
                  file=out)
            last_up = None
            continue
        if 'ev' in v or not any(k in v for k, _ in MEM_KEYS[:-1]):
            continue
        up = v.get('up', 0)
        if cur and (('ws_pid' in v and v['ws_pid'] != cur['pid']) or (last_up is not None and up < last_up)):
            pid = cur['pid']
            close()
            print(f'-- {time.strftime("%m-%d %H:%M:%S", time.localtime(t))} WindowServer pid {pid} -> '
                  f'{v.get("ws_pid", "?")}', file=out)
        last_up = up
        if cur is None:
            cur = {'pid': v.get('ws_pid'), 'first': v, 'last': v}
            n = 0
        cur['last'] = v
        if n % max(1, every) == 0:
            print(row(v), file=out)
            held = None
        else:
            held = v
        n += 1
    close()
    for life in lives:
        a, b = life['first'], life['last']
        hours = (b['t'] - a['t']) / 3600
        parts = []
        for k in MEM_GROWTH:
            if k in a and k in b:
                rate = f' ({(b[k] - a[k]) / hours:+.0f}/h)' if hours > 0 else ''
                parts.append(f'{k} {a[k]}->{b[k]}{rate}')
        print(f'WindowServer pid {life["pid"]}, {hours:.1f} h from '
              f'{time.strftime("%m-%d %H:%M", time.localtime(a["t"]))}: ' + ', '.join(parts), file=out)
    return 0


def export_telemetry(since_days, telemetry_dir=FIELD_DIR / 'telemetry', output=None, now=None, cap_c=95,
                     field_dir=None, stall_dir=None, arms=None, runs=RUNS):
    """F6/F10 (#877, #887): per-segment aggregates of the last `since_days` of telemetry (including pkg/core/gt/psys
    RAPL energy, hibernation/shutdown stops, stalls/lates, policy arm) into a fresh run directory (export.json);
    tools/field-report.py turns it into the four summary tables."""
    since_days = parse_since(since_days)
    now = time.time() if now is None else now
    since_t = now - since_days * 86400
    since_day = time.strftime('%Y-%m-%d', time.localtime(since_t - 86400))   # a day file may start before midnight
    telemetry_dir = Path(telemetry_dir)
    is_live = telemetry_dir == FIELD_DIR / 'telemetry'
    paths = fr.telemetry_files(telemetry_dir, since_day)
    if not paths and (telemetry_dir / 'telemetry').is_dir():
        if field_dir is None:
            field_dir = telemetry_dir
        telemetry_dir = telemetry_dir / 'telemetry'
        paths = fr.telemetry_files(telemetry_dir, since_day)
    elif field_dir is None and telemetry_dir.name == 'telemetry':
        field_dir = telemetry_dir.parent
    if not paths:
        print(f'field export: no telemetry files in {telemetry_dir}', file=sys.stderr)
        return 1
    if stall_dir is not None:
        stall_dir = Path(stall_dir)
    elif field_dir is not None and (Path(field_dir) / 'stall').is_dir():
        stall_dir = Path(field_dir) / 'stall'
    elif (telemetry_dir / 'stall.log').is_file() or (telemetry_dir / 'stall.log.1').is_file():
        stall_dir = telemetry_dir
    elif is_live and Path('/var/log/bigsurf-stall').is_dir():
        stall_dir = Path('/var/log/bigsurf-stall')
    if arms is None and field_dir is not None and (Path(field_dir) / 'arms.json').is_file():
        arms = Path(field_dir) / 'arms.json'
    out = Path(output) if output else Path(runs) / ('export-' + time.strftime('%Y%m%d-%H%M%S', time.localtime(now)))
    if out.exists():
        print(f'field export: {out} exists; choose a fresh directory', file=sys.stderr)
        return 2
    data = fr.export(fr.read_telemetry(paths), since_t, cap_c, arms=arms, stall_dir=stall_dir)
    data.update({'since_days': since_days, 'files': [p.name for p in paths], 'telemetry_dir': str(telemetry_dir)})
    out.mkdir(parents=True)
    (out / 'export.json').write_text(json.dumps(data, indent=1, sort_keys=True) + '\n')
    print(f'{out}: {len(data["segments"])} segments, {data["samples"]} samples, {len(data["gaps"])} gaps over two '
          f'periods, {len(data["hibernations"])} hibernations, {len(data["shutdowns"])} recorder stops')
    return 0


def main(argv=None):
    parser = argparse.ArgumentParser(prog='field', description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = parser.add_subparsers(dest='command', required=True)
    m = sub.add_parser('mark', help='one mark through the recorder')
    m.add_argument('text', nargs='*')
    m.add_argument('--category', default='', choices=('',) + CATEGORIES)
    m.add_argument('--socket', default=SOCKET)
    ls = sub.add_parser('list', help='the field runs on this machine')
    ls.add_argument('--runs', type=Path, default=RUNS)
    pk = sub.add_parser('packet', help='packet.json and issue.md of a run')
    pk.add_argument('run')
    pk.add_argument('--runs', type=Path, default=RUNS)
    pk.add_argument('--field-dir', type=Path, default=FIELD_DIR)
    fl = sub.add_parser('file', help='file one run as an issue, or update the issue of its signature')
    fl.add_argument('run')
    fl.add_argument('--runs', type=Path, default=RUNS)
    fl.add_argument('--field-dir', type=Path, default=FIELD_DIR)
    sy = sub.add_parser('sync', help='file every run in the outbox')
    sy.add_argument('--runs', type=Path, default=RUNS)
    sy.add_argument('--field-dir', type=Path, default=FIELD_DIR)
    pl = sub.add_parser('pull', help='download and extract a filed bundle from GitHub releases (no SSH, #875)')
    pl.add_argument('run', help='field run name (e.g. field-20261129-015000-3d404b)')
    pl.add_argument('--output', type=Path, default=None, help='output directory (default: private/field/<run>/)')
    pl.add_argument('--repo', default=None, help='GitHub repo (default: private/field.json evidence_repo or SForeKeeper/BigSurf)')
    pl.add_argument('--release', default=None, help='release tag override (default: field-YYYY-MM from run name)')
    ex = sub.add_parser('export', help='per-segment telemetry aggregates into a run directory (F6/F10, #877, #887)')
    ex.add_argument('--since', type=_parse_since_arg, required=True, metavar='SPAN',
                    help='how far back to export (e.g. 30d, 12h, or days as a number)')
    ex.add_argument('--telemetry-dir', '--telemetry', dest='telemetry', type=Path, default=FIELD_DIR / 'telemetry',
                    help='the recorder\'s telemetry directory or pulled field directory')
    ex.add_argument('--field-dir', type=Path, default=None,
                    help='field directory holding boots/ and arms.json (inferred from --telemetry-dir when omitted)')
    ex.add_argument('--stall-dir', type=Path, default=None,
                    help='directory with stall.log(.1) for everyday stall attribution')
    ex.add_argument('--arms', default=None,
                    help='optional policy A/B mapping (JSON file or DAY=ARM,... / BOOT=ARM,...)')
    ex.add_argument('--runs', type=Path, default=RUNS,
                    help='run root directory when --output is omitted')
    ex.add_argument('--output', type=Path, help='run directory to create (default: <runs>/export-<time>)')
    ex.add_argument('--cap-c', type=float, default=95, help='the thermal cap the headroom is measured against')
    me = sub.add_parser('mem', help='WindowServer and xe memory over time from the telemetry samples (#1055)')
    me.add_argument('--since', type=_parse_since_arg, default=1, metavar='SPAN', help='how far back (default 1d)')
    me.add_argument('--every', type=int, default=1, help='print every Nth sample of a WindowServer lifetime')
    me.add_argument('--telemetry-dir', '--telemetry', dest='telemetry', type=Path, default=FIELD_DIR / 'telemetry',
                    help="the recorder's telemetry directory")
    un = sub.add_parser('uninstall', help='remove bigsurf-field and bring the stall recorder back')
    un.add_argument('--lease-holder', required=True)
    args = parser.parse_args(argv)
    if args.command == 'mark':
        return mark(' '.join(args.text), args.category, args.socket)
    if args.command == 'list':
        return list_runs(args.runs)
    if args.command == 'packet':
        return write_packet(resolve_run(args.run, args.runs), args.field_dir)
    if args.command == 'file':
        return sync(args.runs, args.field_dir, only=resolve_run(args.run, args.runs))
    if args.command == 'sync':
        return sync(args.runs, args.field_dir)
    if args.command == 'pull':
        return pull_bundle(args.run, args.output, repo=args.repo, release=args.release)
    if args.command == 'export':
        return export_telemetry(args.since, args.telemetry, args.output, cap_c=args.cap_c,
                                field_dir=args.field_dir, stall_dir=args.stall_dir, arms=args.arms, runs=args.runs)
    if args.command == 'mem':
        return mem_trend(args.since, args.telemetry, args.every)
    return uninstall(args.lease_holder)


if __name__ == '__main__':
    raise SystemExit(main())
