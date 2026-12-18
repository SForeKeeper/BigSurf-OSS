#!/usr/bin/env python3
"""#705 app evidence only; run beside the supported measured-boot.

Wait up to 240 seconds for SurfaceGUI to answer status with an unlocked session.
This does not unlock the session or change login settings.

No reboot, boot-argument mutation, trace setup, media capture or recovery here.
The operator supplies the NEW UUID obtained by the supported measured-boot wait.
"""
import argparse
import json
from pathlib import Path
import re
import runpy
import shlex
import subprocess
import sys
import time

ROOT = Path(__file__).resolve().parents[1]
GUI = ROOT / 'tools/surface-gui.py'
APPS = (
    ('Safari', 'com.apple.Safari', ['-a', 'Safari']),
    ('Preview', 'com.apple.Preview', ['-a', 'Preview']),
    ('System Settings', 'com.apple.systempreferences', ['-b', 'com.apple.systempreferences']),
)
POLL = 0.25
OWNER_POLL = 1.0
OWNER_QUERY_END = 235
WINDOW_TIMEOUT = 15


def gui(*command, timeout=20):
    result = subprocess.run([sys.executable, '-I', str(GUI), *command],
                            capture_output=True, text=True, timeout=timeout)
    if result.returncode:
        raise RuntimeError('GUI %r rc=%s: %s %s' %
                           (command, result.returncode, result.stdout, result.stderr))
    value = json.loads(result.stdout)
    if not isinstance(value, dict):
        raise ValueError('GUI reply is not an object')
    if value.get('ok') is False:
        raise RuntimeError('GUI refused: %s' % value)
    return value



def wait_for_gui(timeout=240, *, clock=time.monotonic, sleep=time.sleep):
    """A successful SurfaceGUI status proves its session server is up; require unlocked too.

    Each status subprocess is bounded by both ten seconds and the remaining
    monotonic budget. Early SSH availability, absent LaunchAgent, a locked
    session and transient transport/JSON failures never authorize an app open.
    """
    deadline = clock() + timeout
    last = 'no status yet'
    while True:
        remaining = deadline - clock()
        if remaining <= 0:
            raise RuntimeError('GUI not ready within %g s; no apps launched: %s' % (timeout, last))
        try:
            status = gui('status', timeout=min(10, remaining))
            if clock() < deadline and status.get('locked') is False:
                return status
            last = 'session locked or lock state unavailable'
        except (RuntimeError, ValueError, OSError, subprocess.TimeoutExpired) as error:
            last = str(error)
        sleep(max(0, min(1, deadline - clock())))


LAUNCH_DEADLINE = 220


class LaunchSkipped(RuntimeError):
    """The deadline passed before this app could be opened; never retry it."""


def open_command(app, open_args, boot_epoch, boot_uuid=None):
    # The clock check and open run in one remote process: a timely host request
    # delayed in SSH must not become a late app launch. Pass arguments as data.
    uptime = '($now - %.6f)' % boot_epoch if not boot_uuid else '$mono'
    program = ('my $now = Time::HiRes::time(); '
               'my $mono = Time::HiRes::clock_gettime(Time::HiRes::CLOCK_UPTIME_RAW()); '
               f'if ({uptime} > {LAUNCH_DEADLINE}) '
               '{ print "skipped=launch-deadline\\n"; exit 0; } '
               'printf "%.3f\\n", $now; '
               'printf "launch_mach_s=%.9f\\n", $mono; '
               'my $rc = system "/usr/bin/open", @ARGV; '
               'printf "open_rc=%d\\n", $rc == -1 ? 127 : ($rc & 127 ? 128 + ($rc & 127) : $rc >> 8);')
    guard = ''
    if boot_uuid:
        guard = ('if [ "$(/usr/sbin/sysctl -n kern.bootsessionuuid)" != ' + shlex.quote(boot_uuid)
                 + ' ]; then printf "skipped=wrong-boot\\n"; exit 0; fi; '
                 + '/usr/bin/pgrep -x ' + shlex.quote(app) + ' >/dev/null; '
                 + 'case "$?" in 0) printf "skipped=already-running\\n"; exit 0;; 1) ;; '
                 + '*) printf "skipped=process-query-failed\\n"; exit 0;; esac; ')
    return (guard + 'perl -MTime::HiRes -e ' + shlex.quote(program) + ' -- ' + shlex.join(open_args) + '; '
            'pid=$(/usr/bin/pgrep -n -x ' + shlex.quote(app) +
            ' || true); printf "pid=%s\\n" "$pid"')


def guarded_open(app, open_args, boot_epoch, surface_wall, remote, boot_uuid=None):
    if not boot_uuid and surface_wall() - boot_epoch > LAUNCH_DEADLINE:
        raise LaunchSkipped('launch deadline passed on host; no open sent')
    opened = remote(open_command(app, open_args, boot_epoch, boot_uuid), timeout=15)
    if 'skipped=launch-deadline' in opened.splitlines():
        raise LaunchSkipped('launch deadline passed on Surface; no open performed')
    skipped = re.search(r'^skipped=(.+)$', opened, re.M)
    if skipped:
        raise LaunchSkipped('Surface refused open: ' + skipped.group(1))
    return opened


def visible_window(reply, pid, owner=None):
    return next((w for w in reply.get('windows', [])
                 if (w.get('pid') == pid if pid is not None else owner is not None and w.get('owner') == owner)
                 and w.get('layer') == 0 and w.get('onscreen') and float(w.get('alpha', 1)) > 0), None)


def first_seen_marker(out, row):
    """The first owner launch seen on this boot: measured-boot waits for this file to arm its second trace window."""
    marker = out / 'first-owner-launch.json'
    if marker.exists():
        return
    temporary = marker.with_suffix('.tmp')
    temporary.write_text(json.dumps({'app': row['app'], 'pid': row['pid']}) + '\n')
    temporary.replace(marker)


def observe_owner_launches(args, require_lease, launches, start, uptime, sec, usec):
    rows = {bundle: dict(app=app, bundle=bundle, boottime_sec=sec, boottime_usec=usec,
                         pid=None, poll_interval_s=OWNER_POLL, window_seen=False,
                         launch_method='observed owner launch')
            for app, bundle, _ in APPS}
    # #705: with --launch-window the owner has that many seconds from the writer's readiness (login) to open the
    # three apps, however late in the boot that is; the fixed 220/235 s uptime cut-offs apply only without it.
    windowed = args.launch_window is not None
    deadline = start + (args.launch_window if windowed else OWNER_QUERY_END - uptime)
    deadline_to_start = float('inf') if windowed else start + LAUNCH_DEADLINE - uptime
    first_poll = True
    while time.monotonic() < deadline:
        poll_start = time.monotonic()
        if first_poll and poll_start >= deadline_to_start:
            break
        require_lease(args.lease_holder)
        if time.monotonic() >= deadline:
            break
        try:
            apps = gui('apps', timeout=max(0.05, min(8, deadline - time.monotonic())))
        except (RuntimeError, ValueError, OSError, subprocess.TimeoutExpired) as error:
            print('App observation unavailable: ' + str(error), file=sys.stderr, flush=True)
            time.sleep(max(0, min(poll_start + OWNER_POLL, deadline) - time.monotonic()))
            continue
        running = {a.get('bundle_id'): a.get('pid') for a in apps.get('apps', [])}
        for bundle, row in rows.items():
            if row.get('skipped') or row['window_seen']:
                continue
            pid = running.get(bundle)
            if first_poll and pid is not None:
                row.update(skipped=True, skip_reason='present before observer readiness')
            elif row['pid'] is None:
                if pid is None:
                    row['last_absent_query_tick_before'] = apps.get('tick_before')
                else:
                    row['pid'] = pid
                    row['first_present_query_tick_after'] = apps.get('tick_after')
                    first_seen_marker(args.out, row)
            elif pid != row['pid']:
                row.update(skipped=True, skip_reason='first observed process exited before visibility')
        if first_poll:
            print('ATTENDED READY. Launch Safari, Preview and System Settings once using physical input.', flush=True)
            first_poll = False
        active = [row for row in rows.values() if not row.get('skipped') and not row['window_seen']]
        if not active:
            break
        if any(row['pid'] for row in active) and time.monotonic() < deadline:
            try:
                reply = gui('windows', timeout=max(0.05, min(8, deadline - time.monotonic())))
            except (RuntimeError, ValueError, OSError, subprocess.TimeoutExpired) as error:
                print('Window observation unavailable: ' + str(error), file=sys.stderr, flush=True)
            else:
                for row in active:
                    if row['pid'] and visible_window(reply, row['pid']):
                        row.update(window_seen=True, window_tick_before=reply.get('tick_before'),
                                   window_tick_after=reply.get('tick_after'))
        time.sleep(max(0, min(poll_start + OWNER_POLL, deadline) - time.monotonic()))

    with launches.open('x') as output:
        for row in rows.values():
            output.write(json.dumps(row, separators=(',', ':')) + '\n')
    failures = [r['app'] + ': ' + r.get('skip_reason', 'no first window by cutoff')
                for r in rows.values() if not r['window_seen']]
    (args.out / 'launch-result.json').write_text(json.dumps({
        'ok': not failures, 'failures': failures, 'boot_uuid': args.boot_uuid,
        'launch_method': 'observed owner launch',
    }, indent=2) + '\n')
    return int(bool(failures))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--out', type=Path, required=True,
                        help='same directory as supported measured-boot --out')
    parser.add_argument('--boot-uuid', required=True)
    parser.add_argument('--lease-holder', required=True, help='current Surface lease holder')
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument('--observe-owner-launches', action='store_true',
                      help='observe first launches driven by the owner, without sending events or opening apps')
    mode.add_argument('--require-cold', action='store_true',
                      help='skip an app if a process with its name already exists on this boot')
    parser.add_argument('--launch-window', type=int, metavar='SECONDS',
                        help='with --observe-owner-launches: observe this many seconds from readiness (no uptime '
                             'cut-off); the writer ends earlier once all three first windows are seen')
    parser.add_argument('--quit-at-uptime', type=int, default=301,
                        help='named app quits at this boot uptime (default 301; R19 uses 241)')
    args = parser.parse_args()
    strict_clock = args.require_cold or args.observe_owner_launches
    if args.launch_window is not None and (not args.observe_owner_launches or args.launch_window < 1):
        parser.error('--launch-window needs --observe-owner-launches and at least 1 second')
    if args.quit_at_uptime <= LAUNCH_DEADLINE:
        parser.error('--quit-at-uptime must be after the 220-second app launch deadline')
    args.out.mkdir(parents=True, exist_ok=True)
    launches = args.out / 'launches.jsonl'
    if launches.exists():
        raise RuntimeError('launches.jsonl exists; do not repeat this boot sequence')
    surface = runpy.run_path(str(ROOT / 'tools/surface.py'))
    surface['require_lease'](args.lease_holder)

    def remote(command, timeout=20):
        result = surface['ssh_run'](command, timeout=timeout)
        if result.returncode:
            raise RuntimeError('remote rc=%s: %s' %
                               (result.returncode, result.stderr.decode(errors='replace')))
        return result.stdout.decode(errors='replace')

    status = wait_for_gui()
    # Capture kern.boottime once, not once per launch.
    clock_before = time.time()
    clock_query = ("sysctl -n kern.bootsessionuuid; sysctl -n kern.boottime; "
                   "perl -MTime::HiRes=time -e 'printf \"%.3f\\n\", time; ")
    if strict_clock:
        clock_query += ('printf "%.9f\\n", Time::HiRes::clock_gettime(Time::HiRes::CLOCK_UPTIME_RAW()); ')
    boot = remote(clock_query + "'")
    clock_after = time.time()
    lines = boot.splitlines()
    if not lines or lines[0].strip().upper() != args.boot_uuid.upper():
        raise RuntimeError('wrong boot; no apps launched: ' + boot)
    match = re.search(r'sec\s*=\s*(\d+),\s*usec\s*=\s*(\d+)', boot)
    if not match:
        raise RuntimeError('cannot parse kern.boottime: ' + boot)
    sec, usec = map(int, match.groups())
    boot_epoch = sec + usec / 1_000_000
    remote_now = float(lines[2])
    surface_minus_host = remote_now - (clock_before + clock_after) / 2
    # Offset is measured explicitly; retain the full SSH round-trip uncertainty.
    def surface_wall():
        return time.time() + surface_minus_host
    now_mono = time.monotonic()
    initial_uptime = float(lines[3]) if strict_clock else surface_wall() - boot_epoch
    if not 0 <= initial_uptime <= (7200 if args.launch_window is not None else 240):
        raise RuntimeError('outside pre-300 launch window; no apps launched: %.3f' % initial_uptime)
    (args.out / 'launch-context.json').write_text(json.dumps({
        'boot_uuid': lines[0].strip(), 'kern_boottime_raw': lines[1],
        'launch_method': 'observed owner launch' if args.observe_owner_launches else 'LaunchServices open via SSH',
        'requires_cold_process': strict_clock,
        'owner_exec_deadline_s': LAUNCH_DEADLINE if args.observe_owner_launches else None,
        'launch_window_s': args.launch_window,
        'boottime_sec': sec, 'boottime_usec': usec,
        'remote_wall': remote_now, 'host_wall_before': clock_before,
        'host_wall_after': clock_after,
        'surface_minus_host_s': surface_minus_host,
        'clock_offset_uncertainty_s': (clock_after - clock_before) / 2,
        'initial_uptime': initial_uptime, 'helper_status': status,
        'first_window_wall_clock': 'Surface UNIX wall clock via measured host offset',
        'window_sampling_uncertainty': 'polling plus GUI/SSH transport latency',
    }, indent=2) + '\n')

    if args.observe_owner_launches:
        return observe_owner_launches(args, surface['require_lease'], launches, now_mono, initial_uptime, sec, usec)

    failures = []
    launched = set()
    next_start = now_mono
    with launches.open('x') as output, (args.out / 'launch-details.jsonl').open('x') as detail:
        for app, bundle, open_args in APPS:
            time.sleep(max(0, next_start - time.monotonic()))
            if args.require_cold:
                surface['require_lease'](args.lease_holder)
            launch_start = time.monotonic()
            next_start = launch_start + 15
            row = dict(app=app, bundle=bundle, boottime_sec=sec, boottime_usec=usec,
                       launch_wall=None, launch_uptime=None, pid=None,
                       first_window_wall=None, poll_interval_s=POLL,
                       timeout_s=WINDOW_TIMEOUT, window_seen=False)
            record = {'app': app, 'host_request_wall': time.time(), 'polls': 0}
            try:
                opened = guarded_open(app, open_args, boot_epoch, surface_wall, remote,
                                      lines[0].strip() if args.require_cold else None)
                record['open_raw'] = opened
                row['launch_wall'] = float(opened.splitlines()[0])
                row['launch_uptime'] = row['launch_wall'] - boot_epoch
                stamp = re.search(r'^launch_mach_s=(\d+\.\d+)$', opened, re.M)
                if stamp:
                    row['launch_mach_s'] = float(stamp.group(1))
                pid = re.search(r'^pid=(\d+)$', opened, re.M)
                row['pid'] = int(pid.group(1)) if pid else None
                if not re.search(r'^open_rc=0$', opened, re.M):
                    raise RuntimeError('open failed: ' + opened)
                launched.add(bundle)
                if args.require_cold:
                    row['process_absent_before_open'] = True
                launch_uptime = row.get('launch_mach_s') if args.require_cold else row['launch_uptime']
                if launch_uptime is None or launch_uptime > LAUNCH_DEADLINE:
                    raise RuntimeError('launch was late; no retry')
                deadline = launch_start + WINDOW_TIMEOUT
                while time.monotonic() < deadline:
                    poll_start = time.monotonic()
                    if args.require_cold and row['pid'] is None:
                        apps = gui('apps', timeout=max(0.05, deadline - poll_start)).get('apps', [])
                        pids = {a['pid'] for a in apps if a.get('bundle_id') == bundle and a.get('pid')}
                        if len(pids) == 1:
                            row['pid'] = pids.pop()
                    if time.monotonic() >= deadline:
                        break
                    result = gui('windows', timeout=max(0.05, deadline - time.monotonic()))
                    record['polls'] += 1
                    window = visible_window(result, row['pid'], None if args.require_cold else app)
                    if window:
                        row.update(window_seen=True, first_window_wall=surface_wall(),
                                   window_tick_before=result.get('tick_before'),
                                   window_tick_after=result.get('tick_after'))
                        record['first_window'] = window
                    if row['window_seen']:
                        break
                    time.sleep(max(0, min(POLL - (time.monotonic() - poll_start),
                                          deadline - time.monotonic())))
            except LaunchSkipped as error:
                row.update(skipped=True, skip_reason=str(error))
                record['skipped'] = str(error)
                failures.append('%s: skipped: %s' % (app, error))
            except Exception as error:
                record['error'] = str(error)
                failures.append('%s: %s' % (app, error))
            if not row['window_seen'] and not row.get('skipped'):
                failures.append('%s: no first window in 15s' % app)
            output.write(json.dumps(row, separators=(',', ':')) + '\n')
            output.flush()
            detail.write(json.dumps(record) + '\n')
            detail.flush()

    # App-lifecycle timing only; supported measured-boot owns the boot/trace/workload waits.
    close_at = now_mono + (args.quit_at_uptime - initial_uptime)
    time.sleep(max(0, close_at - time.monotonic()))
    with (args.out / 'closures.jsonl').open('x') as output:
        for app, bundle, _ in APPS:
            if args.require_cold:
                if bundle not in launched:
                    continue
                surface['require_lease'](args.lease_holder)
            closed = {'app': app, 'bundle': bundle, 'host_request_wall': time.time()}
            try:
                wall = float(remote("perl -MTime::HiRes=time -e 'printf \"%.3f\\n\", time'"))
                closed.update(quit_wall=wall, quit_uptime=wall - boot_epoch)
                closed['result'] = gui('quit', bundle, '5', timeout=15)
            except Exception as error:
                closed['error'] = str(error)
                failures.append('%s quit: %s' % (app, error))
            output.write(json.dumps(closed) + '\n')
            output.flush()
    (args.out / 'launch-result.json').write_text(json.dumps({
        'ok': not failures, 'failures': failures,
        'no_retries': True, 'boot_uuid': args.boot_uuid,
    }, indent=2) + '\n')
    return 1 if failures else 0


if __name__ == '__main__':
    try:
        raise SystemExit(main())
    except Exception as error:
        print('Surface launch writer: ' + str(error), file=sys.stderr)
        raise SystemExit(1)
