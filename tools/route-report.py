#!/usr/bin/env python3
"""Shader route report of one Surface session (#619), run on the development Mac with python3 -I.

What the nir routes did since boot (or since --since): per process and function, the pipelines built from SPIR-V
because the NIR route refused a stage (fallback= lines with the refusal), the functions moved by the override list
(override= lines), the lost devices the plugin saw, and the GPU job timeouts with the process that owned the
timed-out queue. Plain text; a quiet day fits on one screen.

  route-report.py [--host ALIAS] [--since 'YYYY-MM-DD HH:MM:SS'] [--out DIR]   collect over ssh into DIR, then report
  route-report.py --from DIR [--since ...]                                     report on files collected earlier

The Surface has no Python, so the report runs here. Collection (or an operator by hand, into DIR) runs these over
ssh, sudo where marked (the password from private/surface-access.json, piped to sudo -S as tools/surface.py does):

  boot.txt      sysctl -n kern.boottime; date +%s; [date -j -f '%Y-%m-%d %H:%M:%S' '<since>' +%s]
  counters.txt  (sudo) for f in /private/var/tmp/BigSurfShaderSpool/.nvmtl-route.* <each OWN_DIRS folder>/.nvmtl-route.*; do
                         case $f in *.tmp) continue;; esac; [ -f "$f" ] && { echo "=== $f"; cat "$f"; }; done
                (the route counter files: one per program and uid, written by the plugin under a nir route; a
                sandboxed process that may not write the spool keeps it in its own temporary directory)
  ring.bin      sysctl -b debug.bigsurfxe_log            (BigSurfXe's log ring, the last 256 KiB since its load)
  uapi.bin      sysctl -b debug.bigsurfxe_uapi_stats     (UapiStats v3: timeout, engine/GT reset and wedge counters)
  override.conf (sudo) cat /Library/GPUBundles/BigSurfShaderStore/route-override.conf   (the owner's override list:
                a line's trailing "# <why>" is its note, printed with the override= line that names it)
  klog.txt      /usr/bin/log show --style compact --start '<boot or since, Surface local time>' --predicate
                'process == "kernel" AND (eventMessage CONTAINS "Timedout job" OR eventMessage CONTAINS "what=job-timeout")'

A job timeout is a BigSurfXe "what=job-timeout" line; its owner is the "what=job-timeout-verdict" line of the same
guc-id (pid=, comm=; BigSurfXe 177 and later) or xe's "GT0: Timedout job: ... guc_id=G ... in <comm> [<pid>]" notice.
The same line can be in the ring and in the unified log; it is counted once. Ring lines carry no wall time (t_ms
counts from the kext's load), so with --since only lines the unified log has are counted. A counter file holds a
process's totals since it started; with --since the files written since then are reported (a process that has not
compiled since keeps an older file and is left out).

For each job timeout the report lists the owning process's candidates: the functions its counter file names as made
through the direct route (fn= lines ending in nir; the most recent 64 distinct ones), the shaders that ran on the GPU
in that process. Refusals of the direct route are kept as records for the compiler work: tools/route-ledger.py.
"""
import argparse, json, re, runpy, shlex, struct, sys, time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
ACCESS = ROOT / 'private/surface-access.json'
SPOOL = '/private/var/tmp/BigSurfShaderSpool'
OVERRIDE_CONF = '/Library/GPUBundles/BigSurfShaderStore/route-override.conf'
# A process whose sandbox may not create files in the spool writes its route files (counter file, refusal records,
# AIR) in the folder its nvmtl.log is in (nvmtl_route_stats_dirs, #623): an app sandbox's container tmp, the per-user
# temporary folder TMPDIR or confstr names (with a process suffix for some XPC services), or /tmp.
OWN_DIRS = ('/Users/*/Library/Containers/*/Data/tmp', '/private/var/folders/*/*/T', '/private/var/folders/*/*/T/*',
            '/private/tmp')
UAPI_NAMES = ['opens-live', 'opens-total', 'opens-refused', 'inflight', 'ioctls', 'ioctl-refused', 'ioctl-etime',
              'ioctl-restart', 'umaps-live', 'umap-bytes-live', 'umaps-total', 'umap-refused-bar2',
              'umap-refused-foreign', 'xe-files-live', 'bo-live', 'bo-bytes-live', 'vm-live', 'execq-live',
              'syncobj-live', 'jobs-submitted', 'jobs-done', 'job-timeouts', 'wedged', 'gt-resets']   # UapiStats.hpp order
V1 = re.compile(r'BigSurfXe: v1 seq=(\d+) t_ms=(\d+) .*?what=(job-timeout(?:-verdict)?) (.*)')
KMSG = re.compile(r'BigSurfXe: kmsg t_ms=(\d+) .*?Timedout job: .*?guc_id=(\d+).*? in (.*?) \[(\d+)\]')
KLOG_TIME = re.compile(r'^(\d{4}-\d\d-\d\d \d\d:\d\d:\d\d)')
COUNTERS = ('fallbacks', 'overrides', 'pipelines.override', 'refusals', 'pipelines.render.nir', 'pipelines.render.spirv',
            'pipelines.compute.nir', 'pipelines.compute.spirv', 'functions.nir', 'written', 'pid', 'fallback.other',
            'override.other', 'device.lost.other')

# ---- reason codes (#619 follow-up) -------------------------------------------------------------------------------
# A fallback reason is "[<code>( @<site>)?] <detail>" (userspace/BigSurfMetal/plugin/nvmtl_route_fail.h). A plugin
# that predates the codes wrote the text alone; it maps to the code the current compiler or plugin gives that check.
LEGACY = [
    (r'AIR intrinsic not implemented in prototype: (\S+)', 'unsupported-intrinsic'),
    (r'LLVM intrinsic not implemented: (\S+)', 'unsupported-llvm-intrinsic'),
    (r'constant buffer\(\d+\): selected resource contract supports only UBO', 'constant-buffer-range'),
    (r'device or threadgroup buffer with constant buffers declared up to', 'constant-buffer-range'),
    (r'unsupported scalar type|unsupported integer width', 'unsupported-type'),
    (r'unsupported pointer|load from unsupported pointer kind', 'unsupported-pointer'),
    (r'unsupported constant: ', 'unsupported-constant'),
    (r'texture index -?\d+ >= \d+ \(ABI v1 non-bindless T# limit\)', 'translator_args.setupArgs'),
    (r'its module is SPIR-V from a path the NIR route does not carry', 'route.spirv-path'),
    (r'^it has no module$', 'route.no-module'),
    (r'more function constants than a recipe holds', 'route.constants-max'),
    (r'a function constant is wider than', 'route.constant-width'),
    (r"pixel-coordinate state (has a LOD bias|names a mode)", 'route.pixel-state'),
    (r'the ICD did not build the pixel-sampler', 'icd.pixel-variant'),
    (r'the ICD did not build the threadgroup-length', 'icd.threadgroup-variant'),
    (r'the ICD did not build', 'icd.pipeline'),
    (r'^override: on the SPIR-V list', 'override'),
]
STATUS = {'-1': 'argument', '-2': 'frontend', '-3': 'adapter', '-4': 'tessellation', '-5': 'mesh', '-6': 'linked-extern',
          '-7': 'visible-function-table', '-8': 'build-id', '-9': 'container'}


def reason_code(why):
    """(code, detail, site, code_from) of a fallback reason: code_from 'plugin' when the text carries its code, else
    'legacy-text' (mapped by LEGACY, else by the bsn_compile status, else 'uncoded')."""
    m = re.match(r'^\[([A-Za-z0-9._-]+)(?: @([^\]]*))?\] ?(.*)$', why or '')
    if m:
        return m.group(1), m.group(3), m.group(2) or '', 'plugin'
    for pat, code in LEGACY:
        if re.search(pat, why or ''):
            return code, why, '', 'legacy-text'
    m = re.search(r'bsn_compile (-\d+): ', why or '')
    if m:
        return STATUS.get(m.group(1), 'internal'), why, '', 'legacy-text'
    return 'uncoded', why or '', '', 'legacy-text'


def by_code(files):
    """The fallback= lines of files grouped by reason code: [(code, functions, processes, uses)], most functions
    first, then most processes."""
    g = {}
    for f in files:
        for n, what, why in f['fallback']:
            c = g.setdefault(reason_code(why)[0], [set(), set(), 0])
            c[0].add(what); c[1].add(f.get('program', '?')); c[2] += n
    return sorted(((k, len(v[0]), len(v[1]), v[2]) for k, v in g.items()), key=lambda t: (-t[1], -t[2], t[0]))


def program_key(name):
    """A program or comm name as the counter file spells it (nvmtl_route_stats_name)."""
    return re.sub(r'[^A-Za-z0-9._-]', '_', name or 'unknown')


def parse_counters(text):
    """counters.txt -> list of {'path', 'program', 'route', 'plugin', counters..., 'fallback': [(n, what, why)],
    'override': [(n, stage, entry, air, line)], 'lost': [line], 'fn': [(stage, entry, library, air, route)]}. A file
    collected on its own (no "=== " line) is one file."""
    files, cur = [], None
    for raw in text.splitlines():
        if raw.startswith('=== ') or (cur is None and raw.startswith('nvmtl-route-stats')):
            cur = {'path': raw[4:] if raw.startswith('=== ') else '', 'fallback': [], 'override': [], 'lost': [], 'fn': []}
            files.append(cur)
            continue
        if cur is None or '=' not in raw:
            continue
        k, v = raw.split('=', 1)
        if k == 'fallback':
            n, what, why = (v.split('\t', 2) + ['', ''])[:3]
            cur['fallback'].append((int(n) if n.isdigit() else 0, what, why))
        elif k == 'override':
            f = (v.split('\t') + [''] * 5)[:5]
            cur['override'].append((int(f[0]) if f[0].isdigit() else 0, f[1], f[2], f[3], f[4]))
        elif k == 'device.lost':
            cur['lost'].append(v)
        elif k == 'fn':
            f = (v.split('\t') + [''] * 5)[:5]
            cur['fn'].append(tuple(f))
        elif k in ('program', 'route', 'plugin'):
            cur[k] = v
        elif k in COUNTERS:
            try:
                cur[k] = int(float(v))
            except ValueError:
                pass
    return files


def timeouts(ring_lines, klog_lines, since_epoch=None, to_epoch=None):
    """The job timeouts in the ring and unified-log lines, each counted once: list of {'seq' or None, 'guc', 'pid',
    'comm', 'verdict', 'when' (log time text or None), 't_ms'}. to_epoch converts a log time text to epoch seconds;
    with since_epoch only lines the unified log has, from then on, count."""
    seen = {}   # line text from "BigSurfXe:" -> log time or None
    for l in klog_lines:
        i = l.find('BigSurfXe:')
        if i < 0:
            continue
        m = KLOG_TIME.match(l)
        when = m.group(1) if m else None
        if since_epoch is not None and (when is None or to_epoch(when) < since_epoch):
            continue
        seen.setdefault(l[i:].rstrip(), when)
    if since_epoch is None:
        for l in ring_lines:
            i = l.find('BigSurfXe:')
            if i >= 0:
                seen.setdefault(l[i:].rstrip(), None)
    v1, kmsg = [], []
    for text, when in seen.items():
        m = V1.search(text)
        if m:
            kv = dict(t.split('=', 1) for t in m.group(4).split() if '=' in t)
            v1.append({'seq': int(m.group(1)), 't_ms': int(m.group(2)), 'kind': m.group(3), 'kv': kv, 'when': when})
            continue
        m = KMSG.search(text)
        if m:
            kmsg.append({'t_ms': int(m.group(1)), 'guc': m.group(2), 'comm': m.group(3), 'pid': m.group(4), 'when': when})
    v1.sort(key=lambda e: e['seq'])
    events = [e for e in v1 if e['kind'] == 'job-timeout']
    out = []
    for e in events:
        guc = e['kv'].get('guc-id')
        verdict = next((x for x in v1 if x['kind'] == 'job-timeout-verdict' and x['seq'] > e['seq'] and x['kv'].get('guc-id') == guc), None)
        notice = next((k for k in kmsg if k['guc'] == guc), None)
        pid = verdict['kv'].get('pid') if verdict else notice['pid'] if notice else None
        comm = verdict['kv'].get('comm') if verdict else notice['comm'] if notice else None
        out.append({'seq': e['seq'], 'guc': guc, 'pid': pid, 'comm': comm, 'verdict': verdict['kv'].get('verdict') if verdict else None,
                    'when': e['when'] or (verdict or {}).get('when'), 't_ms': e['t_ms']})
    if not events:   # a BigSurfXe without v1 timeout lines: xe's notices
        for k in sorted(kmsg, key=lambda k: k['t_ms']):
            out.append({'seq': None, 'guc': k['guc'], 'pid': k['pid'], 'comm': k['comm'], 'verdict': None, 'when': k['when'], 't_ms': k['t_ms']})
    return out


def override_notes(text):
    """route-override.conf -> {line number: note}: a line's text after '#', when the line names a function."""
    notes = {}
    for i, raw in enumerate(text.splitlines(), 1):
        body, _, note = raw.partition('#')
        if body.strip() and note.strip():
            notes[i] = note.strip()
    return notes


def candidates(f):
    """The functions a process made through the direct route (fn= lines ending in nir): (stage, entry, air)."""
    return sorted({(st, en, air) for st, en, _lib, air, route in f.get('fn', []) if route == 'nir'})


def owner_file(t, files):
    """The counter file of the process that owned timeout t: by pid, else by name (a 16-character comm is a prefix)."""
    by_pid = [f for f in files if t['pid'] is not None and str(f.get('pid')) == str(t['pid'])]
    if by_pid:
        return by_pid[0]
    c = program_key(t['comm']) if t['comm'] else None
    if not c:
        return None
    for f in files:
        p = program_key(f.get('program'))
        if p == c or (len(t['comm']) >= 16 and p.startswith(c)):
            return f
    return None


def uapi(raw):
    if len(raw) < 8 + 8 * len(UAPI_NAMES):
        return None
    return dict(zip(UAPI_NAMES, struct.unpack_from('<' + 'Q' * len(UAPI_NAMES), raw, 8)))


def report(d, since_text=None):
    boot = (d / 'boot.txt').read_text().split('\n') if (d / 'boot.txt').exists() else []
    m = re.search(r'sec = (\d+)', boot[0] if boot else '')
    boottime = int(m.group(1)) if m else None
    now = int(boot[1]) if len(boot) > 1 and boot[1].strip().isdigit() else None
    to_epoch = lambda s: time.mktime(time.strptime(s, '%Y-%m-%d %H:%M:%S'))   # the Mac's zone (the Surface's when collected)
    since = None
    if since_text:   # the Surface's conversion when collection made it, else this Mac's
        since = int(boot[2]) if len(boot) > 2 and boot[2].strip().isdigit() else int(to_epoch(since_text))
    start = since if since is not None else boottime
    files_all = parse_counters((d / 'counters.txt').read_text(errors='replace')) if (d / 'counters.txt').exists() else []
    files = [f for f in files_all if start is None or f.get('written', 0) >= start]
    ring = (d / 'ring.bin').read_bytes().decode(errors='replace').split('\n') if (d / 'ring.bin').exists() else []
    klog = (d / 'klog.txt').read_text(errors='replace').split('\n') if (d / 'klog.txt').exists() else []
    tos = timeouts(ring, klog, since, to_epoch)
    xe = uapi((d / 'uapi.bin').read_bytes()) if (d / 'uapi.bin').exists() else None
    notes = override_notes((d / 'override.conf').read_text(errors='replace')) if (d / 'override.conf').exists() else {}

    fmt = lambda e: time.strftime('%Y-%m-%d %H:%M:%S', time.localtime(e)) if e else '?'
    up = f', uptime {(now - boottime) // 3600}h{(now - boottime) % 3600 // 60:02d}m' if now and boottime else ''
    lines = [f'route report {d}: boot {fmt(boottime)}{up}; window ' + (f'since {since_text}' if since_text else 'since boot')]
    routes = sorted({f.get('route', '?') for f in files}); plugins = sorted({f.get('plugin', '?') for f in files})
    lines.append(f'counter files: {len(files)} in the window ({len(files_all) - len(files)} older left out); '
                 f'{" ".join(routes) or "no route"}; plugin {" ".join(plugins) or "-"}')
    fb = sum(f.get('fallbacks', 0) for f in files); ov = sum(f.get('overrides', 0) for f in files)
    ovf = sum(len(f['override']) for f in files)
    xe_text = (f'xe since boot: job-timeouts {xe["job-timeouts"]} gt-resets {xe["gt-resets"]} wedged {xe["wedged"]}'
               if xe else 'xe: no uapi stats')
    lines.append(f'fallbacks {fb}; overrides {ovf} function(s), {ov} use(s); job timeouts {len(tos)}; {xe_text}')
    codes = by_code(files)
    if codes:
        lines.append('fallbacks by code: ' + '; '.join(f'{c} {nf} function(s) {np} process(es) {nu} use(s)' for c, nf, np, nu in codes))
    owned = {}
    for t in tos:
        f = owner_file(t, files)
        owned.setdefault(id(f) if f else None, []).append(t)
    quiet = []
    for f in sorted(files, key=lambda f: (f.get('program', ''), f['path'])):
        mine = owned.get(id(f), [])
        if not (f.get('fallbacks') or f['override'] or f['lost'] or mine or f.get('refusals')):
            quiet.append(f.get('program', '?'))
            continue
        where = '' if f['path'].startswith(SPOOL) else f' ({f["path"].rsplit("/", 1)[0]})'
        lines.append(f'{f.get("program", "?")} pid {f.get("pid", "?")}{where}: render nir {f.get("pipelines.render.nir", 0)} '
                     f'spirv {f.get("pipelines.render.spirv", 0)}, compute nir {f.get("pipelines.compute.nir", 0)} '
                     f'spirv {f.get("pipelines.compute.spirv", 0)}; fallbacks {f.get("fallbacks", 0)}, refusals {f.get("refusals", 0)}, '
                     f'overrides {f.get("overrides", 0)} (pipelines {f.get("pipelines.override", 0)})')
        for n, what, why in f['fallback']:
            lines.append(f'  fallback {n}x {what}: {why}')
        if f.get('fallback.other'):
            lines.append(f'  fallback {f["fallback.other"]}x more, with other reasons')
        for n, stage, entry, air, line in f['override']:
            m = re.match(r'line (\d+)$', line)
            note = notes.get(int(m.group(1))) if m else None
            lines.append(f'  override {n}x {stage} {entry} air={air} ({line})' + (f': {note}' if note else ''))
        if f.get('override.other'):
            lines.append(f'  override {f["override.other"]}x more functions')
        for l in f['lost']:
            lines.append(f'  device lost {l}')
        for t in mine:
            lines.append(f'  job timeout {t["when"] or "t_ms=" + str(t["t_ms"])} guc-id {t["guc"]} {t["comm"]} [{t["pid"]}]'
                         f'{" verdict " + t["verdict"] if t["verdict"] else ""}')
        if mine:
            cands = candidates(f)
            lines.append(f'  candidates ({len(cands)} function(s) made through the direct route in this process):')
            for st, en, air in cands:
                lines.append(f'    {st} {en} air={air}')
    for t in owned.get(None, []):
        lines.append(f'job timeout {t["when"] or "t_ms=" + str(t["t_ms"])} guc-id {t["guc"]} {t["comm"] or "?"} [{t["pid"] or "?"}]'
                     f'{" verdict " + t["verdict"] if t["verdict"] else ""}: no counter file of that process in the window')
    if xe and xe['job-timeouts'] and not tos and not since_text:
        lines.append(f'xe counts {xe["job-timeouts"]} job timeout(s) but no timeout line is in the ring or the log')
    if quiet:
        lines.append(f'quiet ({len(quiet)}: no fallback, override, refusal, lost device or timeout): ' + ', '.join(quiet))
    return '\n'.join(lines)


def surface_transport(host):
    """tools/surface_transport.py's way to HOST (ssh, or local on the device for the access file's own host)."""
    lib = runpy.run_path(str(Path(__file__).with_name('surface_transport.py')))
    return lib['transport'](lib['read_access'](ACCESS), host, connect_timeout=15)


def collect(host, password, out, since_text):
    out.mkdir(parents=True, exist_ok=True)
    via = surface_transport(host)
    def run(cmd, sudo=False):
        stdin = None
        if sudo:  # the password goes on ssh's stdin only, never into the remote command line
            cmd = f"sudo -S -p '' /bin/sh -c {shlex.quote(cmd)}"
            stdin = (password + '\n').encode()
        p = via.run(cmd, stdin, 300)
        if p.returncode:
            sys.stderr.write(f'{host}: {cmd[:80]}... exit {p.returncode}: {p.stderr.decode(errors="replace")[-300:]}\n')
        return p.stdout
    conv = f"; date -j -f '%Y-%m-%d %H:%M:%S' {shlex.quote(since_text)} +%s" if since_text else ''
    (out / 'boot.txt').write_bytes(run('sysctl -n kern.boottime; date +%s' + conv))
    (out / 'counters.txt').write_bytes(run(
        f'for f in {SPOOL}/.nvmtl-route.* {" ".join(d + "/.nvmtl-route.*" for d in OWN_DIRS)}; do case $f in *.tmp) continue;; esac; '
        '[ -f "$f" ] && { echo "=== $f"; cat "$f"; }; done; true', sudo=True))
    (out / 'override.conf').write_bytes(run(f'[ -f {OVERRIDE_CONF} ] && cat {OVERRIDE_CONF}; true', sudo=True))
    (out / 'ring.bin').write_bytes(run('sysctl -b debug.bigsurfxe_log'))
    (out / 'uapi.bin').write_bytes(run('sysctl -b debug.bigsurfxe_uapi_stats'))
    start = (shlex.quote(since_text) if since_text else
             '"$(date -r $(sysctl -n kern.boottime | sed -E \'s/^[^0-9]*([0-9]+).*/\\1/\') \'+%Y-%m-%d %H:%M:%S\')"')
    (out / 'klog.txt').write_bytes(run(
        f'/usr/bin/log show --style compact --start {start} --predicate \'process == "kernel" AND '
        '(eventMessage CONTAINS "Timedout job" OR eventMessage CONTAINS "what=job-timeout")\''))


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--from', dest='src', type=Path, help='report on a directory collected earlier; no ssh')
    ap.add_argument('--out', type=Path, help='where collection writes (default private/route-report/<UTC time>)')
    ap.add_argument('--host', help='ssh alias (default: host in private/surface-access.json)')
    ap.add_argument('--since', help="'YYYY-MM-DD HH:MM:SS', Surface local time (default: since boot)")
    a = ap.parse_args()
    if a.since:
        try:
            time.strptime(a.since, '%Y-%m-%d %H:%M:%S')
        except ValueError:
            ap.error("--since takes 'YYYY-MM-DD HH:MM:SS'")
    d = a.src
    if d is None:
        acc = json.loads(ACCESS.read_text())
        d = a.out or ROOT / 'private/route-report' / time.strftime('%Y%m%dT%H%M%SZ', time.gmtime())
        collect(a.host or acc['host'], acc['sudo_password'], d, a.since)
    print(report(d, a.since))


if __name__ == '__main__':
    main()
