#!/usr/bin/env python3
"""Physical display transitions on the Surface, nir route against spirv route (#105 N3.5, #209/#214). Run with python3 -I.

Builds the capture-ca collector for the Surface (x86_64), copies it with the fixtures library to the Surface and
runs `capture-ca ... --display-transitions` four times inside the logged-in GUI session (a one-shot LaunchAgent in
gui/<uid>; an ssh process has no WindowServer connection, so it cannot switch the display mode): routes nir and
spirv, twice each, with per-route caches kept for the second run, as run Z9's capture-ca pairs. Each run switches
the main display to a mode with the same pixel size and refresh rate but another backing scale, renders, and
switches back (for its own process only; the system restores the mode when the process exits).

Then, on the host: `capture_ca.py --validate --display-transitions` for each run and `compare.py capture` over the
pairs into OUTPUT/ca-compare-display-transitions.txt, which `replay_coverage.py --surface-compare OUTPUT` reads.
Exit 0 when all four runs, validations and the comparison pass.
"""
import argparse
import json
import os
import plistlib
import subprocess
import sys
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[2]
REMOTE = '/tmp/bsn64dt'
GROUP = 'display-transitions'


def ssh(host, command, data=None, check=True):
    run = subprocess.run(['ssh', host, command], input=data, capture_output=True, timeout=300)
    if check and run.returncode:
        raise SystemExit(f'ssh {command[:60]!r} failed ({run.returncode}): {run.stderr.decode(errors="replace").strip()[:300]}')
    return run.stdout.decode(errors='replace')


def in_gui_session(host, label, script, timeout):
    """Run SCRIPT (sh) as a one-shot LaunchAgent in the GUI session; return when it wrote its rc file."""
    rc = f'{REMOTE}/{label}.rc'
    agent = plistlib.dumps({'Label': f'org.bigsurf.n35.{label}', 'ProgramArguments': ['/bin/sh', '-c', f'{script}; echo rc=$? > {rc}'],
                            'RunAtLoad': True, 'KeepAlive': False, 'LimitLoadToSessionType': 'Aqua'})
    plist = f'{REMOTE}/{label}.plist'
    ssh(host, f'rm -f {rc} && cat > {plist}', data=agent)
    ssh(host, f'launchctl bootstrap gui/$(id -u) {plist}')
    deadline = time.monotonic() + timeout
    try:
        while time.monotonic() < deadline:
            out = ssh(host, f'cat {rc} 2>/dev/null', check=False).strip()
            if out.startswith('rc='):
                return int(out[3:])
            time.sleep(2)
        return 124
    finally:
        ssh(host, f'launchctl bootout gui/$(id -u)/org.bigsurf.n35.{label} 2>/dev/null; rm -f {plist}', check=False)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--output', type=Path, required=True, help='new host directory for the runs and the comparison')
    parser.add_argument('--probe-library', type=Path, required=True, help='path to compiled fixtures.metallib')
    parser.add_argument('--compare', type=Path, required=True, help='path to capture comparison script')
    parser.add_argument('--host', help='ssh alias (or set --access / BIGSURF_SURFACE_HOST)')
    parser.add_argument('--access', type=Path, help='JSON file containing {"host": "..."} (see config/surface-access.example.json)')
    parser.add_argument('--timeout', type=int, default=240, help='seconds per run')
    args = parser.parse_args()
    host = args.host or (json.loads(args.access.read_text())['host'] if args.access else os.environ.get('BIGSURF_SURFACE_HOST'))
    if not host:
        raise SystemExit('pass --host SSH_ALIAS, --access ACCESS.json, or set BIGSURF_SURFACE_HOST')
    out = args.output.resolve()
    out.mkdir(parents=True, exist_ok=False)
    collector = out/'collector'
    subprocess.run([sys.executable, '-I', str(HERE/'capture_ca.py'), '--probe-library', str(args.probe_library), '--output',
                    str(collector), '--display-transitions', '--target', 'x86_64-apple-macos14.4', '--build-only'], check=True)
    ssh(host, f'rm -rf {REMOTE} && mkdir -p ' + ' '.join(f'{REMOTE}/s-{r}/{d}' for r in ('nir', 'spirv') for d in ('aircache', 'store', 'mesa')))
    subprocess.run(['scp', '-q', str(collector/'capture-ca'), str(args.probe_library), f'{host}:{REMOTE}/'], check=True)
    plan_rc = in_gui_session(host, 'plan', f'cd {REMOTE} && ./capture-ca --display-plan > plan.json 2> plan.err', 60)
    subprocess.run(['scp', '-q', f'{host}:{REMOTE}/plan.json', f'{host}:{REMOTE}/plan.err', str(out)], check=False)
    print(f'display plan rc={plan_rc}: {(out/"plan.json").read_text()[:300] if (out/"plan.json").is_file() else "no plan"}', flush=True)
    if plan_rc:
        raise SystemExit('no display mode to switch to, or no GUI session: see plan.err')
    lines, failed = [], 0
    for n in (1, 2):
        for route in ('nir', 'spirv'):
            tag = f'ca-{route}-{GROUP}-{n}'
            env = (f'NVMTL_SHADER_COMPILER={route} NVMTL_AIRCACHE={REMOTE}/s-{route}/aircache NVMTL_SHADER_STORE={REMOTE}/s-{route}/store '
                   f'MESA_SHADER_CACHE_DIR={REMOTE}/s-{route}/mesa NVMTL_LOG_PATH={REMOTE}/{tag}.nvmtl.log')
            rc = in_gui_session(host, tag, f'cd {REMOTE} && rm -rf {tag} && env {env} ./capture-ca {REMOTE}/{args.probe_library.name} '
                                           f'{REMOTE}/{tag}/capture --{GROUP} > {tag}.txt 2> {tag}.err', args.timeout)
            local = out/tag
            local.mkdir()
            subprocess.run(['scp', '-rq', f'{host}:{REMOTE}/{tag}/capture', str(local)], check=False)
            subprocess.run(['scp', '-q', f'{host}:{REMOTE}/{tag}.*', str(out)], check=False)
            for name in ('capture-ca', 'commands.json'):
                (local/name).write_bytes((collector/name).read_bytes())
            valid = rc == 0 and subprocess.run([sys.executable, '-I', str(HERE/'capture_ca.py'), '--probe-library', str(args.probe_library),
                                                '--output', str(local), '--display-transitions', '--validate'],
                                               capture_output=True).returncode == 0
            refused = sum(l.count('REFUSED') for l in (out/f'{tag}.nvmtl.log').read_text(errors='replace').splitlines()) \
                if (out/f'{tag}.nvmtl.log').is_file() else -1
            failed += rc != 0 or not valid or (route == 'nir' and refused != 0)
            lines.append(f'{tag} rc={rc} validate={"ok" if valid else "FAIL"} REFUSED={refused}')
            print(lines[-1], flush=True)
    compare = subprocess.run([sys.executable, '-I', str(args.compare), 'capture'] +
                             [str(out/f'ca-{r}-{GROUP}-{n}') for n in (2, 1) for r in ('nir', 'spirv')], capture_output=True, text=True)
    (out/f'ca-compare-{GROUP}.txt').write_text(compare.stdout + compare.stderr)
    lines.append(f'compare rc={compare.returncode}')
    print(compare.stdout.strip() + f'\ncompare rc={compare.returncode}')
    failed += compare.returncode != 0
    (out/'SUMMARY.txt').write_text('\n'.join(lines) + f'\n{"PASS" if not failed else "FAIL"} display transitions\n')
    ssh(host, f'rm -rf {REMOTE}', check=False)
    print('PASS display transitions' if not failed else 'FAIL display transitions')
    return 1 if failed else 0


if __name__ == '__main__':
    raise SystemExit(main())
