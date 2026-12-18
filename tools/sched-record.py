#!/usr/bin/env python3
"""Record scheduler activity on the Surface (#116). Run with python3 -I.

  sched-record.py ktrace-check --output DIR          0.7: 60 s idle ktrace of the scheduler subclass, its size
                                                     and event count
  sched-record.py record SCENARIO --output DIR [...] 0.8: one stock-baseline scenario
  sched-record.py list                               the scenarios

A recording runs on the Surface (host from private/surface-access.json) for the scenario's duration:
`ktrace dump` of DBG_MACH_SCHED (S0x0140) and DBG_TRACE (C0x07), `bigsurf-sched snapshot` at 50 Hz,
`bigsurf-sched energy` at 1 Hz, and battery voltage/current (SAMPowerSource) plus the frontmost app at 1 Hz. The scenario
driver runs as the logged-in user. Everything is copied to DIR with meta.json and removed from the Surface.
It reads and launches apps only; it changes no setting, boot-arg or file outside /tmp.

Load scenarios (build, bgload, call) put load on the machine and are refused unless --allow-load is given.
Pass it only when the coordinator says the owner allowed them; each is capped at 60 s.
Needs bigsurf-sched installed at /usr/local/libexec/bigsurf-sched.
"""
import argparse
import datetime
import hashlib
import json
import pathlib
import shlex
import subprocess
import sys
import time

ROOT = pathlib.Path(__file__).resolve().parent.parent
ACCESS = ROOT / 'private' / 'surface-access.json'
CLI = '/usr/local/libexec/bigsurf-sched'
FILTER = 'S0x0140,C0x07'
APPS = ['TextEdit', 'Calculator', 'Preview', 'Notes', 'Calendar', 'Maps']


def scroll(seconds):
    steps = int(seconds / 0.05)
    script = (f'tell application "Safari" to repeat {steps} times\n'
              'do JavaScript "window.scrollBy(0, (Math.floor(Date.now() / 3000) % 2) ? -40 : 40)" in document 1\n'
              'delay 0.05\nend repeat')
    return bounded(seconds, f'osascript -e {shlex.quote(script)}')


def bounded(seconds, command):
    """Runs command in its own process group; the whole group is killed after `seconds` even if ssh dies."""
    perl = ('setpgrp(0,0); my $p = fork; if (!$p) { exec @ARGV } '
            f'$SIG{{ALRM}} = sub {{ kill "TERM", -$$; exit 0 }}; alarm {int(seconds)}; waitpid $p, 0')
    return f'perl -e {shlex.quote(perl)} /bin/sh -c {shlex.quote(command)}'


def driver(name, a):
    if name == 'idle':
        return 'sleep 296'
    if name == 'playback':
        if not a.video:
            sys.exit('playback needs --video PATH (a local file on the Surface)')
        return (f'open -a "QuickTime Player" {shlex.quote(a.video)}; sleep 3; '
                'osascript -e \'tell application "QuickTime Player" to play document 1\'; sleep 52; '
                'osascript -e \'tell application "QuickTime Player" to quit\'')
    if name == 'scroll':
        return f'open -a Safari {shlex.quote(a.url)}; sleep 4; {scroll(50)}'
    if name == 'launch':
        steps = [f'open -a {shlex.quote(app)}; sleep 4' for app in APPS]
        steps += [f'osascript -e {shlex.quote(f"tell application {chr(34)}{app}{chr(34)} to quit")}' for app in APPS]
        return '; '.join(steps)
    if name == 'build':
        if not a.build_cmd:
            sys.exit('build needs --build-cmd COMMAND (run on the Surface, killed after 56 s)')
        return f'open -a Safari {shlex.quote(a.url)}; sleep 2; {bounded(56, a.build_cmd)} & {scroll(54)}; wait'
    if name == 'bgload':
        spin = bounded(56, ' & '.join(['taskpolicy -b /bin/sh -c "while :; do :; done"'] * 4) + '; wait')
        return f'open -a Safari {shlex.quote(a.url)}; sleep 2; {spin} & {scroll(54)}; wait'
    if name == 'call':
        return 'sleep 56'
    raise KeyError(name)


SCENARIOS = {  # name: (seconds, load, what the operator must have arranged)
    'idle': (300, False, 'desktop idle, nothing launched by hand'),
    'playback': (60, False, '--video PATH: a local video file on the Surface'),
    'scroll': (60, False, 'Safari: Develop > Allow JavaScript from Apple Events; --url'),
    'launch': (60, False, f'apps {", ".join(APPS)} closed beforehand'),
    'build': (60, True, '--build-cmd: a build on the Surface; Safari scrolling in front'),
    'bgload': (60, True, '4 taskpolicy -b spin threads; Safari scrolling in front'),
    'call': (60, True, 'a video call already running (manual)'),
}


class Surface:
    def __init__(self):
        access = json.loads(ACCESS.read_text())
        self.host, self.password = access['host'], access['sudo_password']

    def run(self, command, *, sudo=False, check=True, timeout=None):
        if sudo:
            command = f"sudo -S -p '' /bin/sh -c {shlex.quote(command)}"
        return subprocess.run(['ssh', self.host, command], input=(self.password + '\n') if sudo else '',
                              capture_output=True, text=True, check=check, timeout=timeout)

    def start(self, command):
        process = subprocess.Popen(['ssh', self.host, f"sudo -S -p '' /bin/sh -c {shlex.quote(command)}"],
                                   stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
        process.stdin.write(self.password + '\n')
        process.stdin.close()
        return process

    def fetch(self, remote, local):
        subprocess.run(['scp', '-q', '-r', f'{self.host}:{remote}/.', str(local)], check=True)
        self.run(f'rm -rf {shlex.quote(remote)}', sudo=True)


def finish(output, meta):
    files = {p.name: hashlib.sha256(p.read_bytes()).hexdigest() for p in sorted(output.iterdir()) if p.is_file()}
    meta['files'] = files
    (output / 'meta.json').write_text(json.dumps(meta, indent=2) + '\n')
    print(f'evidence: {output} ({len(files)} files)')


def new_output(path):
    output = path.resolve()
    if output.exists():
        sys.exit(f'output exists: {output}')
    output.mkdir(parents=True)
    return output


def ktrace_check(a):
    s, output = Surface(), new_output(a.output)
    remote = '/tmp/bss0-ktrace-check'
    started = datetime.datetime.now(datetime.timezone.utc).isoformat()
    script = (f'rm -rf {remote}; mkdir -p {remote}; cd {remote}; '
              f'ktrace dump -f {FILTER} -T 60 trace.ktrace > ktrace.log 2>&1; echo "dump exit $?" >> ktrace.log; '
              'ls -l trace.ktrace > check.txt 2>&1; '
              'echo "events: $(ktrace trace -R trace.ktrace --csv 2>/dev/null | wc -l)" >> check.txt; '
              'ktrace trace -R trace.ktrace 2>&1 | head -40 > sample.txt; '
              f'chown -R $SUDO_USER {remote}')
    result = s.run(script, sudo=True, check=False, timeout=240)
    s.fetch(remote, output)
    finish(output, {'item': '0.7', 'filter': FILTER, 'seconds': 60, 'started': started, 'exit': result.returncode,
                    'stderr': result.stderr[-2000:]})
    print((output / 'check.txt').read_text())


def record(a):
    seconds, load, _ = SCENARIOS[a.scenario]
    if load and not a.allow_load:
        sys.exit(f'{a.scenario} is a load scenario; it needs --allow-load, given only when the owner allowed it')
    drive = driver(a.scenario, a)
    s, output = Surface(), new_output(a.output)
    stamp = datetime.datetime.now(datetime.timezone.utc).strftime('%Y%m%dT%H%M%S')
    remote = f'/tmp/bss0-{stamp}'
    recorders = (f'cd {remote} && sysctl -n kern.bigsurf_sched.status > status-before.txt 2>&1; '
                 f'ktrace dump -f {FILTER} -T {seconds} trace.ktrace > ktrace.log 2>&1 & '
                 f'{CLI} snapshot 50 {seconds} > snapshot.csv 2> snapshot.err & '
                 f'{CLI} energy 1 {seconds} > energy.txt 2> energy.err & '
                 f'wait; sysctl -n kern.bigsurf_sched.status > status-after.txt 2>&1; chown -R $SUDO_USER {remote}')
    sampler = (f'i=0; while [ $i -lt {seconds} ]; do date +%s; '
               # The Surface's battery is SAMPowerSource (an IOPMPowerSource, drivers/SAMClients); there is no
               # AppleSmartBattery. Its setVoltage/setAmperage/setExternalConnected publish these keys.
               'ioreg -rc SAMPowerSource -w0 | grep -E \'"(Voltage|Amperage|ExternalConnected|CurrentCapacity|SampleValid)" =\'; '
               'lsappinfo info -only name "$(lsappinfo front)"; sleep 1; i=$((i+1)); done')
    started = datetime.datetime.now(datetime.timezone.utc).isoformat()
    s.run(f'mkdir {remote}')  # owned by the user, so the user-side sampler can write into it
    background = s.start(recorders)
    time.sleep(2)
    front = subprocess.Popen(['ssh', s.host, f'{sampler} > {remote}/power-front.txt 2>&1'],
                             stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    result = s.run(drive, check=False, timeout=seconds + 60)
    front.wait(timeout=seconds + 60)
    log = background.communicate(timeout=seconds + 120)[0]
    s.fetch(remote, output)
    (output / 'driver.txt').write_text(f'$ {drive}\nexit {result.returncode}\n{result.stdout}{result.stderr}')
    finish(output, {'item': '0.8', 'scenario': a.scenario, 'seconds': seconds, 'load': load, 'started': started,
                    'recorder_log': log[-2000:], 'driver_exit': result.returncode})


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = p.add_subparsers(dest='command', required=True)
    k = sub.add_parser('ktrace-check')
    k.add_argument('--output', type=pathlib.Path, required=True)
    r = sub.add_parser('record')
    r.add_argument('scenario', choices=sorted(SCENARIOS))
    r.add_argument('--output', type=pathlib.Path, required=True)
    r.add_argument('--allow-load', action='store_true', help='allow build/bgload/call; only with the owner\'s permission')
    r.add_argument('--video', help='playback: video file path on the Surface')
    r.add_argument('--url', default='https://en.wikipedia.org/wiki/Special:Random', help='scroll/build/bgload page')
    r.add_argument('--build-cmd', help='build: command run on the Surface, killed after 56 s')
    sub.add_parser('list')
    a = p.parse_args()
    if a.command == 'list':
        for name, (seconds, load, note) in SCENARIOS.items():
            print(f'{name:9} {seconds:4d} s {"LOAD (--allow-load) " if load else ""}{note}')
    elif a.command == 'ktrace-check':
        ktrace_check(a)
    else:
        record(a)


if __name__ == '__main__':
    main()
