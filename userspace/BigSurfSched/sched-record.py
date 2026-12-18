#!/usr/bin/env python3
"""Record one Surface scheduler review window from the development Mac.

Use 'list' for the shared workload definitions. The capture reads the active
policy, so the operator can use the same command before and after a rules try.
"""
import argparse
import datetime
import json
from pathlib import Path
import runpy
import shlex
import subprocess
import uuid

TOOLS = Path(__file__).resolve().parents[2] / 'tools'
stock = runpy.run_path(str(TOOLS / 'sched-record.py'))
CLI = shlex.quote('/Library/Application Support/BigSurf/sched/bigsurf-sched')
SCENARIOS = stock['SCENARIOS']

# The controller stays outside the workload's process group. A deadline is a
# normal end of the scenario; an early command failure is evidence of a failed run.
BOUNDED = """import os, signal, subprocess, sys
seconds, command, deadline, *apps = sys.argv[1:]
def interrupted(signum, frame):
    raise SystemExit(128 + signum)
for sig in (signal.SIGTERM, signal.SIGHUP):
    signal.signal(sig, interrupted)
p = subprocess.Popen(['/bin/sh', '-ec', command], start_new_session=True)
try:
    result = p.wait(timeout=float(seconds))
    if deadline == 'spin' and result == 0:
        result = 1
except subprocess.TimeoutExpired:
    result = 124 if deadline == 'fail' else 0
finally:
    try:
        os.killpg(p.pid, signal.SIGKILL)
    except ProcessLookupError:
        pass
    p.wait()
    for app in apps:
        script = f'if application "{app}" is running then tell application "{app}" to quit'
        try:
            cleanup = subprocess.run(['osascript', '-e', script], timeout=5)
            if cleanup.returncode:
                result = 1
        except (OSError, subprocess.TimeoutExpired):
            result = 1
sys.exit(result if result >= 0 else 128 - result)
"""


def bounded(seconds, cmd, deadline='fail', apps=()):
    return shlex.join(['python3', '-I', '-c', BOUNDED, str(seconds), cmd, deadline, *apps])


def workload(args):
    name = args.scenario
    if name == 'launch':
        apps = stock['APPS']
        steps = '; '.join(f'open -a {shlex.quote(app)}; sleep 4' for app in apps)
        return bounded(58, steps, apps=apps)
    if name == 'playback':
        if not args.video:
            raise SystemExit('playback needs --video PATH')
        play = shlex.join(['osascript', '-e', 'tell application "QuickTime Player" to play document 1'])
        return bounded(58, f'open -a "QuickTime Player" {shlex.quote(args.video)}; sleep 3; {play}; sleep 52',
                       apps=['QuickTime Player'])
    if name not in ('scroll', 'bgload', 'build'):
        return stock['driver'](name, args)
    seconds = 50 if name == 'scroll' else 54
    script = (f'set finishTime to (current date) + {seconds}\ntell application "Safari"\n'
              'repeat while (current date) < finishTime\n'
              'do JavaScript "window.scrollBy(0, (Math.floor(Date.now() / 3000) % 2) ? -40 : 40)" in document 1\n'
              'delay 0.05\nend repeat\nend tell')
    scroll = bounded(seconds + 2, shlex.join(['osascript', '-e', script]))
    launch = bounded(4, 'open -a Safari ' + shlex.quote(args.url))
    if name == 'scroll':
        return f'{launch}; sleep 4; {scroll}'
    if name == 'build' and not args.build_cmd:
        raise SystemExit('build needs --build-cmd')
    busy = 'exec taskpolicy -b /bin/sh -c "while :; do :; done"'
    loads = [bounded(56, args.build_cmd, 'finish')] if name == 'build' else [bounded(56, busy, 'spin')] * 4
    # Each worker has its own deadline and PID. A taskpolicy startup failure must
    # survive the successful completion of scrolling and of the other workers.
    start = ' '.join(f'{load} & pids="$pids $!";' for load in loads)
    return (f'{launch}; sleep 2; pids=""; {start} result=0; {scroll} || result=$?; '
            'for pid in $pids; do wait "$pid" || result=$?; done; exit "$result"')



def capture_script(seconds, workload):
    """One bounded remote shell owns the children. The workload and front-app
    observation run as the login user; the trace and policy socket require root.
    Each child has an exit status because POSIX wait without a pid loses failures.
    """
    front = f'''i=0
while [ "$i" -lt {seconds} ]; do
    date +%s
    /usr/sbin/ioreg -rc SAMPowerSource -w0 | /usr/bin/grep -E '"(Voltage|Amperage|ExternalConnected|SampleValid)" ='
    /usr/bin/lsappinfo info -only name "$(/usr/bin/lsappinfo front)"
    sleep 1
    i=$((i+1))
done'''
    return f'''set -eu
state() {{
    sysctl -n kern.bigsurf_sched.status > "status-$1.txt"
    sysctl -n kern.bootsessionuuid > "boot-$1.txt"
    {CLI} status > "daemon-$1.txt"
    {CLI} stats > "stats-$1.txt"
    {CLI} rules show > "rules-$1.json"
    owner_rules='/Library/Application Support/BigSurf/sched/rules.json'
    if [ -f "$owner_rules" ]; then
        /usr/bin/shasum -a 256 "$owner_rules" > "persisted-$1.txt"
    else
        echo absent > "persisted-$1.txt"
    fi
    {CLI} app list > "apps-$1.txt"
    /bin/ps -axww -o pid=,comm= > "processes-$1.txt"
}}
login_uid=$(id -u "$SUDO_USER")
as_user() {{
    /bin/launchctl asuser "$login_uid" /usr/bin/sudo -u "$SUDO_USER" "$@"
}}
state before
ktrace dump -f {stock['FILTER']} -T {seconds} trace.ktrace >ktrace.log 2>&1 & trace=$!
{CLI} snapshot 50 {seconds} >snapshot.csv 2>snapshot.err & snapshot=$!
{CLI} trace-all {seconds} >rings.csv 2>rings.err & rings=$!
{CLI} energy 1 {seconds} >energy.txt 2>energy.err & energy=$!
as_user /bin/sh -ec {shlex.quote(front)} >power-front.txt 2>power-front.err & front=$!
sleep 2
result=0
as_user /bin/sh -ec {shlex.quote(workload)} >driver.txt 2>&1 || result=$?
for child in "$trace" "$snapshot" "$rings" "$energy" "$front"; do
    wait "$child" || result=1
done
state after
exit "$result"
'''


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest='command', required=True)
    commands.add_parser('list')
    record = commands.add_parser('record')
    record.add_argument('scenario', choices=sorted(SCENARIOS))
    record.add_argument('--output', required=True, type=Path)
    record.add_argument('--allow-load', action='store_true')
    record.add_argument('--video')
    record.add_argument('--url', help='fixed page for the two scrolling windows')
    record.add_argument('--build-cmd')
    args = parser.parse_args()
    if args.command == 'list':
        for scenario, (seconds, load, note) in SCENARIOS.items():
            print(f'{scenario:9} {seconds:4}s {"--allow-load" if load else "":12} {note}')
        return
    seconds, load, _ = SCENARIOS[args.scenario]
    if load and not args.allow_load:
        parser.error('this scenario needs --allow-load and owner approval')
    if args.scenario in ('scroll', 'bgload', 'build') and not args.url:
        parser.error('supply the same --url for both recordings')
    drive = workload(args)
    output = stock['new_output'](args.output)
    surface = stock['Surface']()
    remote = '/tmp/bigsurf-sched-' + uuid.uuid4().hex
    # A user-owned directory permits scp after a failed recorder as well. Keep
    # the remote copy until fetch succeeds, including on a broken connection.
    surface.run(f'umask 077 && mkdir {remote}')
    print(f'capture directory on Surface: {remote}', flush=True)
    try:
        result = surface.run(f'set -e\ncd {remote}\n' + capture_script(seconds, drive),
                             sudo=True, check=False, timeout=seconds + 180)
        code, detail = result.returncode, result.stderr.strip()
    except subprocess.TimeoutExpired:
        code, detail = 124, 'SSH capture deadline expired'
    meta = {'scenario': args.scenario, 'seconds': seconds, 'workload': drive,
            'completed_at': datetime.datetime.now(datetime.timezone.utc).isoformat(), 'exit': code}
    (output / 'capture.json').write_text(json.dumps(meta, indent=2) + '\n')
    surface.run(f'chown -R "$SUDO_USER" {remote}', sudo=True, timeout=30)
    if code == 124:
        # SSH may have left the remote recorder unwinding. Keep its originals
        # until the operator has the last diagnostics.
        subprocess.run(['scp', '-q', '-r', f'{surface.host}:{remote}/.', str(output)], check=True, timeout=120)
    else:
        surface.fetch(remote, output)
    if code:
        raise SystemExit(f'capture failed ({code}): {detail}; evidence in {output}')
    print(output)


if __name__ == '__main__':
    main()
