#!/usr/bin/env python3
"""Ledger of the direct shader route's failures (#619 follow-up), run on the development Mac with python3 -I.

Under bigsurf_shader_compiler=nir-fallback every function goes to the direct compiler (AIR -> NIR); one it refuses is
built from SPIR-V and counted. The plugin keeps, once per process and distinct compile, a refusal record and the
function's AIR (userspace/BigSurfMetal/plugin/nvmtl_route_fail.h) beside its route counter file. This tool gathers
them into one ledger, kept under private/compiler/ledger/ (git-ignored):

  ledger.json   one entry per failing function (stage, entry, AIR hash): reason code and detail, the processes, how
                often it was seen, the first and last session, the saved inputs, status open or fixed
  inputs/       the harvested records and AIR files (.nvmtl-fail.*, .nvmtl-air.<sha256>), as the plugin wrote them
  sessions/     what each harvest collected

  route-ledger.py harvest --session NAME [--host ALIAS]   collect over ssh (the route report's files, the records and
                                                           AIR files), then merge
  route-ledger.py harvest --session NAME --from DIR        the same merge from a folder collected earlier: counter
                                                           files, plugin logs (*.log) and records under DIR
  route-ledger.py ingest DIR --session NAME                the same as harvest --from DIR
  route-ledger.py summary                                  the fix queue: open entries by reason code
  route-ledger.py records                                  every fallback has a harvested record with its AIR
                                                           (exit 1 when one has none)
  route-ledger.py verify [--frontend DYLIB] [--x86_64]     replay every saved input through the host compiler

The Surface has no Python; harvest runs base-system commands over ssh (sudo, the password piped as tools/surface.py
does): tar of /private/var/tmp/BigSurfShaderSpool/.nvmtl-{fail,air}.* and the same names in every
folder of route-report.py's OWN_DIRS (a sandboxed process keeps them in its own temporary folder), plus tools/route-report.py's
collection. A merge is idempotent: a session already merged adds nothing; an entry is keyed by stage, entry and the
first 12 hex digits of its AIR's SHA-256 (as the counter file's fn= lines spell it).

Counter files name functions only for the first 16 distinct reasons of a process; a function made only as SPIR-V
under the route (fn= lines) whose reason the file does not name takes the reason of the plugin log's refusal line for
it ("nir-fallback: <entry> (<stage>) refused by the NIR route (<reason>)", code_from "log"), else the one reason the
file gives for its stage, else code "unattributed". A log's refusal of a function no counter file names is entered too
(program from the counter files' pid= lines). Reasons from a plugin that predates refusal codes are mapped to the codes
the current compiler gives (code_from "legacy-text", route-report.py LEGACY). An entry's code is the function's current
reason: a code that says only how it became SPIR-V (DERIVED) never replaces another; otherwise the most recent
session's, and within a session a record's over a text's.

verify builds userspace/BigSurfMetal/tests/RouteFailReplay.c and runs every saved input through the frontend library
(default: the host build of build_cpu.py, build/n6.2/host-arm64; --frontend another one, --x86_64 for a kit's
x86_64 library under Rosetta). An entry whose inputs the compiler now accepts is marked fixed; one it still refuses
stays open with the code it gives (reproduced: the same code as recorded, or for a record whose frontend gave no
codes, the same bsn_status). Codes of the plugin's own checks (route.*),
the ICD (icd.*) and overrides are not the compiler's to fix and are never marked fixed by a replay.

records lists the fallbacks without a harvested record. An override (#619) is not one: the plugin sends a listed
function to SPIR-V before the direct compiler is asked (nvmtl_bsn_module), so there is no refusal to record or replay;
its entry carries the owner's note instead. A function with no module (route.no-module) has no AIR to save.
"""
import argparse, hashlib, importlib.util, io, json, re, shlex, shutil, subprocess, sys, tarfile, time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
LEDGER = ROOT / 'private/compiler/ledger'
ACCESS = ROOT / 'private/surface-access.json'
REPLAY_SRC = ROOT / 'userspace/BigSurfMetal/tests/RouteFailReplay.c'
HOST_FRONTEND = ROOT / 'build/n6.2/host-arm64/mesa/src/bigsurf/libbigsurf_air2nir.dylib'
NAME = re.compile(r'^\.nvmtl-(fail\.[0-9a-f]{32}\.[A-Za-z0-9._-]+\.\d+|air\.[0-9a-f]{64})$')
NOT_COMPILER = ('route.', 'icd.', 'override')


def _report_module():
    spec = importlib.util.spec_from_file_location('route_report', ROOT / 'tools/route-report.py')
    m = importlib.util.module_from_spec(spec); spec.loader.exec_module(m)
    return m


# ---- reasons -------------------------------------------------------------------------------------------------------
RR = _report_module()
reason_code = RR.reason_code   # "[<code> @<site>] <detail>", or an older plugin's text mapped to the code (route-report.py)
# Codes that say only how a function ended up as SPIR-V, not why the direct compile refused it: any other code for the
# same function replaces them.
STATUS_CODES = set(RR.STATUS.values()) | {'internal'}   # a bsn_status's code (nvmtl_route_fail_status_code)
DERIVED = ('unattributed', 'uncoded', 'route.spirv-path', 'route.no-module')
# A plugin log line for a refused compile (NVMTLShaderRoute.m nvmtl_route_link_stage's caller): its pid, entry, stage
# and reason.
LOG_REFUSAL = re.compile(r'^pid (\d+) NVMTL: nir-fallback: (\S+) \((vertex|fragment|kernel|object|mesh|tile|visible)\) '
                         r'refused by the NIR route \((.*)$')


# The device line names the program: "pid N NVMTL: -[BigSurfMTLDevice initWithAcceleratorPort:P] in <program>".
LOG_PROGRAM = re.compile(r'^pid (\d+) NVMTL: -\[BigSurfMTLDevice initWithAcceleratorPort:\d+\] in (.+)$')


def log_refusals(text, programs):
    """[(pid, stage, entry, reason)] of a plugin log's refusal lines; programs gets {pid: program} of its device lines."""
    out = []
    for line in text.splitlines():
        m = LOG_PROGRAM.match(line)
        if m:
            programs[m.group(1)] = m.group(2)
            continue
        m = LOG_REFUSAL.match(line)
        if m:
            rest = m.group(4)
            why = rest.split(') - ', 1)[0] if ') - ' in rest else rest[:-1] if rest.endswith(')') else rest
            out.append((int(m.group(1)), m.group(3), m.group(2), why))
    return out


def fallback_function(what):
    """(stage, entry) of the function a fallback= line names, or None (a pipeline both of whose stages failed)."""
    m = re.search(r'\((vertex|fragment) (\S+)\)$', what)
    if m:
        return m.group(1), m.group(2)
    m = re.match(r'^kernel (\S+)', what)
    return ('kernel', m.group(1)) if m else None


# ---- the ledger ------------------------------------------------------------------------------------------------------
def load(path):
    if path.exists():
        return json.loads(path.read_text())
    return {'schema': 1, 'sessions': [], 'entries': {}}


def save(ledger, path):
    path.parent.mkdir(parents=True, exist_ok=True)
    tmp = path.with_suffix('.tmp')
    tmp.write_text(json.dumps(ledger, indent=1, sort_keys=True) + '\n')
    tmp.replace(path)


def entry_key(stage, entry, air):
    return f'{stage}\t{entry}\t{(air or "-")[:12]}'


def rank(code, code_from):
    """How much a code says: a record's or the owner's override 3, a reason from text or a log 1, a derived one 0."""
    return 3 if code_from in ('record', 'override') else 0 if code in DERIVED else 1


def note(ledger, session, *, stage, entry, air, program, code, detail, site='', code_from, count=1, library=None, inp=None):
    """Adds one sighting of a failing function. The same session and program counted again keeps the larger count
    (snapshots of one counter file), so a rerun adds nothing. The entry's code is the function's current reason:
    a derived code (DERIVED) never replaces another; otherwise the most recent session's, and within a session the one
    that says most (rank). Every code it was seen with is kept under codes."""
    k = entry_key(stage, entry, air)
    e = ledger['entries'].get(k)
    order = ledger['sessions']
    if e is None and air and air != '-' and entry_key(stage, entry, '-') in ledger['entries']:
        # The function seen before without its AIR (a log line or a fallback with no fn= line): now it has one.
        e = ledger['entries'][k] = ledger['entries'].pop(entry_key(stage, entry, '-'))
        e['air'] = air
    if e is None:
        e = ledger['entries'][k] = {'stage': stage, 'entry': entry, 'air': air or '-', 'code': code, 'detail': detail,
                                    'site': site, 'code_from': code_from, 'code_session': session, 'codes': {},
                                    'processes': [], 'counts': {}, 'count': 0, 'first_seen': session,
                                    'last_seen': session, 'inputs': {}, 'library': library, 'status': 'open'}
    if air and len(air) > len(e['air']) and air.startswith(e['air'].rstrip('-')):
        e['air'] = air
    if library and not e.get('library'):
        e['library'] = library
    def say(c, cf, ses):
        r = rank(c, cf)
        return (r > 0, order.index(ses), r)
    if say(code, code_from, session) >= say(e['code'], e['code_from'], e['code_session']):
        e.update(code=code, detail=detail, site=site, code_from=code_from, code_session=session)
    seen = e['codes'].setdefault(code, [])
    if session not in seen:
        seen.append(session); seen.sort(key=order.index)
    s = f'{session}\t{program}'
    e['counts'][s] = max(e['counts'].get(s, 0), max(count, 1))
    e['count'] = sum(e['counts'].values())
    if program not in e['processes']:
        e['processes'].append(program); e['processes'].sort()
    if order.index(session) < order.index(e['first_seen']):
        e['first_seen'] = session
    if order.index(session) > order.index(e['last_seen']):
        e['last_seen'] = session
    if inp:
        e['inputs'].setdefault(inp['id'], inp)
    return e


def parse_record(text):
    if not text.startswith('nvmtl-route-fail 1\n'):
        return None
    kv, consts = {}, 0
    for line in text.splitlines()[1:]:
        k, _, v = line.partition('=')
        if k == 'constant':
            consts += 1
        elif k not in ('link',):
            kv[k] = v
    kv['constants'] = consts
    return kv


def _air_ok(path, name):
    """1 when path holds the bytes its name (.nvmtl-air.<sha256>) names."""
    return path.is_file() and hashlib.sha256(path.read_bytes()).hexdigest() == name[len('.nvmtl-air.'):]


def ingest(ledger, src, session, inputs_dir):
    """Merges the counter files, plugin logs and records under src as session. Returns (counter files, records)."""
    if session not in ledger['sessions']:
        ledger['sessions'].append(session)
    nfiles = nrec = 0
    notes = {}
    for conf in src.rglob('override.conf'):
        notes.update(RR.override_notes(conf.read_text(errors='replace')))
    counters, logs, log_programs = [], [], {}
    for path in sorted(p for p in src.rglob('*') if p.is_file() and p.suffix in ('.txt', '.log', '') and not p.name.startswith('.')):
        try:
            if path.stat().st_size >= (64 << 20):
                continue
            text = path.read_text(errors='replace')
        except OSError:
            continue
        if 'nvmtl-route-stats' in text[:4096]:
            counters.extend(RR.parse_counters(text))
        elif path.suffix == '.log' and ' NVMTL: ' in text:
            logs.extend(log_refusals(text, log_programs))
    # The plugin logs' refusals: the reason of a function the counter files name without one (or only by how it ended
    # up as SPIR-V), and the functions past a counter file's caps.
    programs = {**log_programs, **{str(f.get('pid')): f.get('program', '?') for f in counters}}
    logged = {}
    for pid, st, en, why in logs:
        logged.setdefault((st, en), {}).setdefault(why, set()).add(programs.get(str(pid), f'pid{pid}'))
    def from_log(st, en):
        whys = logged.get((st, en))
        if not whys:
            return None
        why = max(whys, key=lambda w: (reason_code(w)[0] not in DERIVED, len(whys[w]), w))
        code, detail, site, _ = reason_code(why)
        return code, detail, site, 'log'
    named = set()
    for f in counters:
        nfiles += 1
        program = f.get('program', '?')
        fns = {}
        for st, en, lib, air, route in f['fn']:
            fns.setdefault((st, en, air), {'lib': lib, 'routes': set()})['routes'].add(route)
        by_stage = {}
        for n, what, why in f['fallback']:
            code, detail, site, cf = reason_code(why)
            fs = fallback_function(what)
            if not fs:
                continue
            st, en = fs
            if code in DERIVED and from_log(st, en):
                code, detail, site, cf = from_log(st, en)
            by_stage.setdefault(st, set()).add((code, detail, site, cf))
            airs = [a for (s2, e2, a), v in fns.items() if s2 == st and e2 == en and 'spirv' in v['routes']] or \
                   [a for (s2, e2, a) in fns if s2 == st and e2 == en] or ['-']
            for a in airs:
                named.add((st, en, a)); named.add((st, en))
                note(ledger, session, stage=st, entry=en, air=a, program=program, code=code, detail=detail, site=site,
                     code_from=cf, count=n)
        for (st, en, a), v in fns.items():   # made only as SPIR-V under the route, reason not named per function
            if v['routes'] != {'spirv'} or (st, en, a) in named:
                continue
            if any(o[1] == st and o[2] == en for o in f['override']):
                continue
            one = by_stage.get(st, set())
            code, detail, site, cf = from_log(st, en) or (next(iter(one)) if len(one) == 1 else (
                'unattributed', 'made as SPIR-V under the route; the counter file names no single reason for it', '', 'legacy-text'))
            named.add((st, en))
            note(ledger, session, stage=st, entry=en, air=a, program=program, code=code, detail=detail, site=site, code_from=cf)
        for n, st, en, air, line in f['override']:   # the owner's record of a miscompile or hang
            m = re.match(r'line (\d+)$', line)
            why = notes.get(int(m.group(1))) if m else None
            note(ledger, session, stage=st, entry=en, air=air, program=program, code='override',
                 detail=why or f'on the override list ({line})', code_from='override', count=n)
    for (st, en), whys in sorted(logged.items()):   # refused, but named by no counter file
        if (st, en) in named:
            continue
        known = [e['air'] for e in ledger['entries'].values() if e['stage'] == st and e['entry'] == en]
        code, detail, site, cf = from_log(st, en)
        for program in sorted(set().union(*whys.values())):
            note(ledger, session, stage=st, entry=en, air=known[0] if len(known) == 1 else '-', program=program,
                 code=code, detail=detail, site=site, code_from=cf)
    for path in sorted(src.rglob('.nvmtl-fail.*')):
        if not NAME.match(path.name) or not path.is_file():
            continue
        r = parse_record(path.read_text(errors='replace'))
        if not r:
            continue
        nrec += 1
        inputs_dir.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(path, inputs_dir / path.name)
        air = None
        if r.get('air.file', '-') != '-' and r['air.file'] == f'.nvmtl-air.{r.get("air.sha256")}' and _air_ok(path.parent / r['air.file'], r['air.file']):
            air = r['air.file']
            if not (inputs_dir / air).exists():
                shutil.copyfile(path.parent / air, inputs_dir / air)
        linked_ok = True
        for line in path.read_text(errors='replace').splitlines():   # linked functions' AIR, checked against its name
            if line.startswith('link='):
                name = line.split('\t')[-1]
                if NAME.match(name) and _air_ok(path.parent / name, name):
                    if not (inputs_dir / name).exists():
                        shutil.copyfile(path.parent / name, inputs_dir / name)
                else:
                    linked_ok = False
        code, status_code = r.get('code', 'uncoded'), None
        if code in STATUS_CODES:   # a frontend without refusal codes: the code its text maps to, as a counter file's
            mapped = reason_code(r.get('detail', ''))[0]
            if mapped not in STATUS_CODES and mapped != 'uncoded':
                code, status_code = mapped, r['code']
        inp = {'id': r['id'], 'record': path.name, 'air': air if linked_ok else None, 'constants': r['constants'],
               'options': r.get('options', '-') != '-', 'code': code, 'status_code': status_code, 'status': r.get('status'),
               'site': r.get('site'), 'frontend': r.get('frontend')}
        note(ledger, session, stage=r.get('stage', '?'), entry=r.get('entry', '?'), air=r.get('air.sha256'),
             program=r.get('program', '?'), code=code, detail=r.get('detail', ''),
             site=r.get('site', '-') if r.get('site') != '-' else '', code_from='record',
             library=r.get('library') if r.get('library') != '-' else None, inp=inp)
    return nfiles, nrec


# ---- summary and verify ------------------------------------------------------------------------------------------
def queue(ledger):
    """The fix queue: open entries grouped by code, most functions first, then most processes."""
    groups = {}
    for e in ledger['entries'].values():
        if e['status'] != 'open':
            continue
        g = groups.setdefault(e['code'], {'code': e['code'], 'functions': 0, 'processes': set(), 'count': 0, 'inputs': 0, 'examples': []})
        g['functions'] += 1; g['processes'].update(e['processes']); g['count'] += e['count']
        g['inputs'] += 1 if e['inputs'] else 0
        g['examples'].append(e)
    out = sorted(groups.values(), key=lambda g: (-g['functions'], -len(g['processes']), g['code']))
    for g in out:
        g['examples'].sort(key=lambda e: (-len(e['processes']), -e['count'], e['entry']))
    return out


def summary(ledger):
    q = queue(ledger)
    fixed = sum(1 for e in ledger['entries'].values() if e['status'] == 'fixed')
    lines = [f'route ledger: {len(ledger["entries"])} failing function(s), {fixed} fixed, sessions {", ".join(ledger["sessions"]) or "-"}',
             f'{"code":<28} {"functions":>9} {"processes":>9} {"seen":>5} {"inputs":>6}  example detail']
    for g in q:
        ex = g['examples'][0]
        lines.append(f'{g["code"]:<28} {g["functions"]:>9} {len(g["processes"]):>9} {g["count"]:>5} {g["inputs"]:>6}  '
                     f'{ex["stage"]} {ex["entry"][:48]}: {ex["detail"][:90]}')
        for e in g['examples'][:8]:
            v = e.get('verify') or {}
            lines.append(f'    {e["stage"]:<8} {e["entry"][:60]:<60} air={e["air"][:12]} {",".join(e["processes"])[:60]}'
                         + (f' [verify {v.get("result")}{" " + v["code"] if v.get("code") else ""}]' if v else ''))
        if len(g['examples']) > 8:
            lines.append(f'    ... {len(g["examples"]) - 8} more')
    return '\n'.join(lines)


def records(ledger):
    """(fallbacks, without a record, overrides): the entries the direct route refused, those of them no harvested
    record with its AIR covers (route.no-module has none to save), and the override entries, which need none."""
    ents = list(ledger['entries'].values())
    overrides = [e for e in ents if e['code_from'] == 'override']
    fallbacks = [e for e in ents if e['code_from'] != 'override']
    missing = [e for e in fallbacks if e['code'] != 'route.no-module' and
               (e['code_from'] != 'record' or not any(i.get('air') for i in e['inputs'].values()))]
    return fallbacks, missing, overrides


def mark(e, results, frontend):
    """Sets e's status from its inputs' replay results ([{rc, code, ...}]): fixed when the compiler accepts every
    input of a compiler refusal; open with the code it gives otherwise."""
    v = {'when': time.strftime('%Y-%m-%dT%H:%M:%SZ', time.gmtime()), 'frontend': frontend}
    if not results:
        v['result'] = 'no input'
    elif all(r['rc'] == 0 for r in results):
        v['result'] = 'accepted'
    else:
        bad = next(r for r in results if r['rc'] != 0)
        # A record made by a frontend without refusal codes carries its status's code (frontend, adapter, ...): the
        # host compiler reproduces it when it refuses with that status.
        want = bad.get('recorded') or {}
        v.update(result='refused', code=bad['code'], site=bad.get('site', ''), detail=bad.get('detail', ''),
                 reproduced=bad['code'] in (e['code'], want.get('code')) or
                 (want.get('code') in STATUS_CODES and str(bad['rc']) == str(want.get('status'))))
    e['verify'] = v
    if v['result'] == 'accepted' and not e['code'].startswith(NOT_COMPILER):
        e['status'] = 'fixed'
    elif v['result'] == 'refused':
        e['status'] = 'open'
    return e


def replay_tool(x86_64, base=LEDGER):
    exe = base / 'bin' / ('route-fail-replay-x86_64' if x86_64 else 'route-fail-replay')
    if not exe.exists() or exe.stat().st_mtime < REPLAY_SRC.stat().st_mtime:
        exe.parent.mkdir(parents=True, exist_ok=True)
        subprocess.run(['xcrun', 'clang'] + (['-arch', 'x86_64'] if x86_64 else []) +
                       ['-Wall', '-Wextra', '-Werror', str(REPLAY_SRC), '-o', str(exe)], check=True)
    return exe


def verify(ledger, inputs_dir, frontend, x86_64=False, runner=None):
    """Replays every saved input; runner(record path) -> {rc, code, ...} (default: the replay tool)."""
    if runner is None:
        exe = replay_tool(x86_64, inputs_dir.parent)
        def runner(rec):
            cmd = (['arch', '-x86_64'] if x86_64 else []) + [str(exe), str(frontend), str(rec)]
            p = subprocess.run(cmd, capture_output=True, text=True, timeout=300)
            if p.returncode:
                return {'rc': None, 'error': p.stderr.strip()[-300:]}
            return json.loads(p.stdout)
    tag = f'{frontend} sha256 {hashlib.sha256(Path(frontend).read_bytes()).hexdigest()[:12]}' if Path(frontend).exists() else str(frontend)
    done = 0
    for e in ledger['entries'].values():
        results = []
        for inp in e['inputs'].values():
            if not inp.get('air'):
                continue
            r = runner(inputs_dir / inp['record'])
            if r.get('rc') is None:
                continue
            r['recorded'] = {'code': inp.get('status_code') or inp.get('code'), 'status': inp.get('status')}
            results.append(r); done += 1
        if e['inputs'] or e['status'] == 'fixed':
            mark(e, results, tag)
    return done


def harvest(host, password, session, base=LEDGER):
    d = base / 'sessions' / session
    rr = _report_module()
    rr.collect(host, password, d, None)
    names = ('.nvmtl-fail.*', '.nvmtl-air.*')
    globs = ' '.join(f'{d.lstrip("/")}/{n}' for d in (rr.SPOOL,) + rr.OWN_DIRS for n in names)
    cmd = (f"cd / && for f in {globs}; do case $f in *.tmp) continue;; esac; [ -f \"$f\" ] && echo \"$f\"; done | "
           "/usr/bin/tar -cf - -T -")
    cmd = f"echo {shlex.quote(password)} | sudo -S -p '' /bin/sh -c {shlex.quote(cmd)}"
    p = rr.surface_transport(host).run(cmd, None, 600)
    if p.returncode:
        sys.stderr.write(f'{host}: tar of the records exit {p.returncode}: {p.stderr.decode(errors="replace")[-300:]}\n')
    rec = d / 'records'
    with tarfile.open(fileobj=io.BytesIO(p.stdout), mode='r:') as t:
        for m in t.getmembers():
            name = Path(m.name)
            if not m.isreg() or not NAME.match(name.name) or m.size > (8 << 20):
                continue
            # The folder it came from, flattened: the spool or one sandbox container.
            sub = 'spool' if 'BigSurfShaderSpool' in m.name else re.sub(r'[^A-Za-z0-9._-]', '_', '/'.join(name.parts[:-1]))
            out = rec / sub / name.name
            out.parent.mkdir(parents=True, exist_ok=True)
            out.write_bytes(t.extractfile(m).read())
    return d


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--ledger', type=Path, default=LEDGER, help='ledger folder (default private/compiler/ledger)')
    sub = ap.add_subparsers(dest='cmd', required=True)
    h = sub.add_parser('harvest'); h.add_argument('--session', required=True); h.add_argument('--host')
    h.add_argument('--from', dest='src', type=Path, help='merge a folder collected earlier (a harvest, a run directory); no ssh')
    i = sub.add_parser('ingest'); i.add_argument('dir', type=Path); i.add_argument('--session', required=True)
    sub.add_parser('summary'); sub.add_parser('records')
    v = sub.add_parser('verify'); v.add_argument('--frontend', type=Path, default=HOST_FRONTEND); v.add_argument('--x86_64', action='store_true')
    a = ap.parse_args()
    path, inputs = a.ledger / 'ledger.json', a.ledger / 'inputs'
    ledger = load(path)
    if a.cmd in ('harvest', 'ingest'):
        if not re.match(r'^[A-Za-z0-9._-]+$', a.session):
            ap.error('--session takes [A-Za-z0-9._-]')
        if a.cmd == 'harvest' and a.src is None:
            acc = json.loads(ACCESS.read_text())
            src = harvest(a.host or acc['host'], acc['sudo_password'], a.session, a.ledger)
        else:
            src = a.dir if a.cmd == 'ingest' else a.src
            if not src.is_dir():
                ap.error(f'{src}: not a folder')
        nf, nr = ingest(ledger, src, a.session, inputs)
        save(ledger, path)
        print(f'{a.session}: {nf} counter file(s), {nr} record(s) merged from {src}')
        print(summary(ledger))
    elif a.cmd == 'summary':
        print(summary(ledger))
    elif a.cmd == 'records':
        fb, missing, ov = records(ledger)
        print(f'records: {len(fb) - len(missing)} of {len(fb)} fallback function(s) have a harvested record with its AIR; '
              f'{len(missing)} without; {len(ov)} override(s), which need none')
        for e in missing:
            print(f'    without a record: {e["stage"]} {e["entry"]} {e["code"]} ({e["code_from"]}) {",".join(e["processes"])}')
        for e in ov:
            print(f'    override: {e["stage"]} {e["entry"]} air={e["air"][:12]} {",".join(e["processes"])}')
        sys.exit(1 if missing else 0)
    else:
        n = verify(ledger, inputs, a.frontend, a.x86_64)
        save(ledger, path)
        print(f'verify: {n} input(s) replayed through {a.frontend}')
        print(summary(ledger))


if __name__ == '__main__':
    main()
