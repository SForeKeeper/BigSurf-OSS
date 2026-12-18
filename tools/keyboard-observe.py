#!/usr/bin/env python3
"""Prepare a bounded SYSTEM-job keyboard observation window (#703), offline.

This tool never connects to the Surface. Transfer the prepared directory to its
printed fixed remote stage, then run window.sh with surface.py root-script.
"""
import argparse
import hashlib
import pathlib
import plistlib
import re
import shlex
import shutil
import uuid


def window_script(label, stage, digest, source, device, event, duration, *, _commands=None,
                  _runtime_root='/private/var/run', _launchd_root='/Library/LaunchDaemons', _ticks=None):
    # Private overrides exist solely to exercise this production cleanup logic
    # against launchctl/filesystem doubles; no CLI exposes command substitution.
    commands = dict(launchctl='/bin/launchctl', log='/usr/bin/log', identity='/usr/bin/id',
                    sleep='/bin/sleep')
    commands.update(_commands or {})
    q = shlex.quote
    runtime = f'{_runtime_root}/{label}'
    plist = f'{_launchd_root}/{label}.plist'
    binary = f'{runtime}/bigsurf-keyboard-observe'
    job = dict(Label=label, ProgramArguments=[binary, source, str(device), str(event), str(duration)],
               RunAtLoad=True, ProcessType='Interactive', UserName='root',
               StandardOutPath=f'{runtime}/observer.txt', StandardErrorPath=f'{runtime}/observer.err')
    xml = plistlib.dumps(job).decode()
    ticks = _ticks if _ticks is not None else (duration + 999) // 1000 + 10
    return f'''#!/bin/sh
set -eu
umask 077
[ "$({q(commands['identity'])} -u)" = 0 ] || exit 77
stage={q(stage)}
runtime={q(runtime)}
plist={q(plist)}
label={q(label)}
# A unique job and runtime directory: never adopt/bootout an existing job.
[ ! -e "$runtime" ] && [ ! -e "$plist" ] || exit 73
if {q(commands['launchctl'])} print "system/$label" >/dev/null 2>&1; then exit 73; fi
/bin/mkdir "$runtime"
owned=1
cleanup() {{
  status=$?
  trap - EXIT HUP INT TERM
  if [ "$owned" = 1 ]; then
    {q(commands['launchctl'])} bootout "system/$label" >/dev/null 2>&1 || true
    /bin/rm -f "$plist"
    # Keep only evidence from our own unique run; never remove staged input.
    /bin/cp "$runtime"/observer.txt "$stage"/observer.txt 2>/dev/null || true
    /bin/cp "$runtime"/observer.err "$stage"/observer.err 2>/dev/null || true
    # Preserve the bounded request/decision context: tccd may put the helper
    # attribution and AUTHREQ_RESULT on different lines joined by request ID.
    {q(commands['log'])} show --start "$started" --style compact --info --debug --predicate 'process == "tccd"' >"$stage/tccd.txt" 2>"$stage/tccd.err" || true
    printf '%s\\n' 'tccd decision line missing until an actual helper PID/request-ID decision is identified in tccd.txt; no grant inferred from silence or attribution alone' >"$stage/tccd-missing.txt"
    /bin/rm -rf "$runtime"
  fi
  exit "$status"
}}
started=$(/bin/date '+%Y-%m-%d %H:%M:%S')
trap cleanup EXIT
trap 'exit 130' HUP INT TERM
/bin/cp "$stage/bigsurf-keyboard-observe" "$runtime/bigsurf-keyboard-observe"
actual=$(/usr/bin/shasum -a 256 "$runtime/bigsurf-keyboard-observe")
[ "${{actual%% *}}" = {q(digest)} ] || exit 65
/bin/chmod 500 "$runtime/bigsurf-keyboard-observe"
/bin/cat >"$plist" <<'BIGSURF_JOB_PLIST'
{xml}BIGSURF_JOB_PLIST
/bin/chmod 600 "$plist"
{q(commands['launchctl'])} bootstrap system "$plist" || exit 70
ready=0
i=0
while [ "$i" -lt {ticks} ]; do
  if [ -f "$runtime/observer.txt" ]; then
    if /usr/bin/grep -q 'event=ready ' "$runtime/observer.txt" && [ "$ready" = 0 ]; then
      printf '%s\\n' 'READY: exact losing keyboard observing; perform only the scheduled hold/move now'
      ready=1
    fi
    if /usr/bin/grep -Eq 'event=(no-access|incomplete|identity-unavailable|identity-rejected|open-failed) ' "$runtime/observer.txt"; then
      printf '%s\\n' 'INCOMPLETE: no owner retry or extra transition'
      exit 2
    fi
    if /usr/bin/grep -q 'event=observed-release ' "$runtime/observer.txt"; then
      printf '%s\\n' 'OBSERVED: correlate scalar release with the shared transition; not standalone issue acceptance'
      exit 0
    fi
  fi
  i=$((i+1))
  {q(commands['sleep'])} 1
done
printf '%s\\n' 'INCOMPLETE: observation deadline; no owner retry or extra transition'
exit 2
'''


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--helper', type=pathlib.Path, required=True)
    p.add_argument('--output', type=pathlib.Path, required=True)
    p.add_argument('--remote-stage', required=True)
    p.add_argument('--losing', choices=['wired', 'ble'], required=True)
    p.add_argument('--device-id', type=lambda x: int(x, 0), required=True)
    p.add_argument('--event-id', type=lambda x: int(x, 0), required=True)
    p.add_argument('--duration-ms', type=int, default=45000)
    a = p.parse_args()
    if not re.fullmatch(r'/private/tmp/bigsurf-keyboard-[A-Za-z0-9_-]+', a.remote_stage):
        p.error('remote-stage must be a unique /private/tmp/bigsurf-keyboard-NAME directory')
    if not (1000 <= a.duration_ms <= 120000) or not (0 < a.device_id < 2**64 and 0 < a.event_id < 2**64):
        p.error('invalid duration or numeric registry identity')
    a.output.mkdir(parents=True, exist_ok=False)
    helper = a.helper.resolve()
    digest = hashlib.sha256(helper.read_bytes()).hexdigest()
    shutil.copyfile(helper, a.output / 'bigsurf-keyboard-observe')
    label = 'org.bigsurf.keyboard-observe.' + uuid.uuid4().hex
    script = window_script(label, a.remote_stage, digest, a.losing, a.device_id, a.event_id, a.duration_ms)
    (a.output / 'window.sh').write_text(script)
    (a.output / 'helper.sha256').write_text(digest + '\n')
    print(f'Stage {a.output.resolve()} at {a.remote_stage}; job={label}; helper SHA256={digest}')
    print(f'Run: python3 -I tools/surface.py root-script {a.output.resolve() / "window.sh"} --timeout {(a.duration_ms + 999)//1000 + 30}')


if __name__ == '__main__':
    main()
