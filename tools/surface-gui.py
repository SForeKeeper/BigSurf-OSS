#!/usr/bin/env python3
"""Drive the Surface's GUI session from the host. Run with python3 -I.

  build [--output DIR] [--identity NAME]
                        compile tools/surface-gui/SurfaceGUI.swift into DIR/BigSurfGUI.app (default build/surface-gui;
                        a new DIR per build keeps earlier builds as they are) for x86_64 and sign it; --identity NAME
                        overrides the first Apple Development identity (a stable identity keeps the privacy grants
                        across rebuilds; `-` is ad hoc)
  install [--from DIR]  copy DIR/BigSurfGUI.app (default build/surface-gui) to ~/Applications on the Surface and
                        (re)start its LaunchAgent in the logged-in GUI session. First start asks the owner, on the
                        Surface, for Accessibility and Screen Recording.
  screenshot LOCAL.png  capture the Surface's screen and fetch it
  capture-encode hevc   #461 one in-process ScreenCaptureKit snapshot, display 0 (LP0); fixed
                        /Users/Shared/enc461-iosurface/hevcencode, captured.hevc, reference.bgra.
                        Capture <=20 s, capture+encode <=120 s within 130 s parent bound, <=2 s cleanup
  capture-encode ffmpeg 40|80 OUTPUT
                        #781 in-process ScreenCaptureKit -> fixed /Users/Shared/bigsurf-r18-781/capture-ffmpeg
                        receiver and sibling interposer, private Mach surfaces and per-frame pipe ACKs.
                        OUTPUT must be under that root, named output40.h264 / output80.h264 to match bitrate.
                        Parent directory must exist without symlinks; 300 complete live frames / 20 s;
                        action deadline 30 s plus at most 2 s cleanup. Screen Recording grant required;
                        no approval/reset/bypass. Refuses existing output/reference/logs. JSON includes ok,
                        exit_code (actual child status; termination_reason exit|signal), output, reference (HEVC),
                        stdout/stderr paths (OUTPUT.stdout.log / OUTPUT.stderr.log), timed_out and reaped.
                        Does not fetch files. Nonzero child exit or deadline makes the CLI exit 1.
  play APP [--title TEXT] [--wait S] [--for N]
                        start playback in APP's document window: waits (up to S s, default 20) until APP, by the
                        name the window list shows ("QuickTime Player"), has a document window (layer 0, at least
                        200x150 points, its title containing TEXT when given) on two polls in a row and is frontmost,
                        then sends key 49 (space) --app APP; with --for, then waits N s. Nothing is sent before:
                        the reply is {"ok":false,"error":"window not ready: ...","sent":false} (exit 1). APP is not
                        activated: `open -a APP FILE` first.
  quit-user-apps [--keep NAME|BUNDLE_ID]... [--relaunched APP] [--park-relaunched] [--wait S] [--settle S] [--ready S]
                        #118 empty-desktop scene, before the fixed workload: quits every regular application of the
                        console user (and accessory ones with a window on screen) by pid with its own Quit (`quit`,
                        the quit Apple event; never a force quit, never a key), except Finder (its windows are closed),
                        this helper and each --keep (comma lists allowed). APP (default TextEdit, `none` for no app),
                        which the workload launches again, first has its windows closed; windows of it left on another
                        space or minimized are quit with it (the workload relaunches it with `open -F`, so none is
                        restored). With --park-relaunched its windows are minimized and it stays running (park-windows
                        is asked again for up to 20 s while a minimize is still pending; then the app is quit as
                        above). The caller then runs restore-windows. Each quit waits up to S s
                        (default 15); then --settle S (default 10) and another round for applications the login is
                        still reopening (3 rounds at most). Waits up to --ready S (default 90) for the helper. Nothing
                        is reopened. Prints the JSON reply, and the Scene line (the workload's scene marker's count
                        of the current space) on stderr. Exit 0: the space shows no application window; 2: an
                        application did not quit (it stays running with any save sheet or dialog up: `refused`); 3:
                        windows remain; 1: helper or session error (locked: nothing is quit). Accessory applications
                        with windows only off screen are reported, not quit; the workload's away scene marker reads
                        the space it visits and frame-budget.py marks a run with any window there not comparable.
  <command> [args...]   anything else goes to the helper and its JSON reply is printed:
                        status | windows [all] | apps | ax [PID|front] [DEPTH] | open ARGS... | move X Y |
                        click X Y [right] [double] | drag X1 Y1 X2 Y2 [STEPS] [STEP_MS] | drag-paced X1 Y1 X2 Y2 STEPS INTERVAL_MS | scroll DY [DX] |
                        key CODE [cmd+ctrl+alt+shift+fn] | type TEXT
                        Input goes to whatever application is frontmost, which the owner may have changed.
                        key and type need a target: --app NAME|BUNDLE_ID|PID posts only while that application
                        is frontmost (else nothing is posted and the reply is {"error":"frontmost is ...",
                        "sent":false}, exit 1); --any states that whatever is frontmost is intended (the login
                        window, system-wide shortcuts). move, click, drag and scroll take --app optionally. The
                        target is never activated: bring it forward with `open -a` or a click first.
                        Examples: key 12 cmd --app com.apple.QuickTimePlayerX;  type hello --app TextEdit
                        quit APP [WAIT_S] NSRunningApplication.terminate() (the app's own Quit, never a force
                                          quit) of the app with that bundle id, name or pid; replies running,
                                          requested, exited (within WAIT_S, default 5, at most 120); still
                                          running: left running, the reply names its sheet or dialog
                                          (`dialog`) and window titles; refused when it is not running
                        windows [all]     the current space's on-screen windows; `all` adds every other window
                                          (other spaces, minimized, ordered out) with onscreen false
                        apps              running applications: pid, bundle_id, name, policy (regular,
                                          accessory, prohibited), hidden, self (this helper)
                        close-window APP  presses the close button of APP's main window through Accessibility;
                                          replies the window it closed; refused when APP is not running, has no
                                          window or the window has unsaved changes
                        Prefer quit / close-window to Cmd-Q / Cmd-W: they act on the named app, not the frontmost.
                        workload OWNER  (D4a fixed workload: opens its own copy of /Users/Shared/bigsurf-d4a/d4a.txt in
                        /tmp/bigsurf-workload with OWNER, sets that window to 656x422 at 160,200 and works on it alone: 3 drags,
                        a pointer-only sweep, 5 Mission Control cycles, 5 space switches and back; needs a second space; other
                        OWNER windows are ignored; at the end it closes its window if unedited and removes its file (reply
                        `window`); `jq -c '.markers[]'` of the reply is summarize.py's workload.jsonl;
                        workload-window-preflight OWNER prepares and closes the disposable window without posting input.
                        touches /tmp/nvmtl-passtime-request 0.3 s before Mission Control close and space back of iteration 3)

Coordinates are global points, top-left origin; `status` gives the screen size in points and the display mode's
pixel size (the backing store under HiDPI).
"""
import json
import plistlib
import runpy
import shlex
import subprocess
import sys
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
ACCESS = ROOT / 'private' / 'surface-access.json'
SOURCE = ROOT / 'tools' / 'surface-gui' / 'SurfaceGUI.swift'
APP = ROOT / 'build' / 'surface-gui' / 'BigSurfGUI.app'
BUNDLE_ID = 'org.bigsurf.SurfaceGUI'
LABEL = 'org.bigsurf.surface-gui'
REMOTE_APP = 'Applications/BigSurfGUI.app'
REMOTE_BIN = REMOTE_APP + '/Contents/MacOS/BigSurfGUI'


def die(message):
    sys.exit('surface-gui: ' + message)


def ssh(command, data=None, check=True, timeout=120):
    lib = runpy.run_path(str(Path(__file__).with_name('surface_transport.py')))
    try:
        via = lib['transport'](json.loads(ACCESS.read_text()))
    except lib['TransportError'] as e:
        die(str(e))
    result = via.run(command, data, timeout)
    if check and result.returncode:
        die(f'remote command failed ({result.returncode}): {command}\n{result.stderr.decode(errors="replace")[:600]}')
    return result


def build(args):
    identity, app = None, APP
    while args:
        if len(args) < 2 or args[0] not in ('--identity', '--output'):
            die('build [--output DIR] [--identity NAME]')
        if args[0] == '--identity':
            identity = args[1]
        else:
            app = Path(args[1]).resolve() / APP.name
        args = args[2:]
    if identity is None:
        found = subprocess.run(['security', 'find-identity', '-v', '-p', 'codesigning'], capture_output=True, text=True).stdout
        names = [line.split('"')[1] for line in found.splitlines() if '"Apple Development' in line]
        identity = names[0] if names else '-'
    macos = app / 'Contents' / 'MacOS'
    macos.mkdir(parents=True, exist_ok=True)
    (app / 'Contents' / 'Info.plist').write_bytes(plistlib.dumps({
        'CFBundleIdentifier': BUNDLE_ID, 'CFBundleName': 'BigSurfGUI', 'CFBundleExecutable': 'BigSurfGUI',
        'CFBundlePackageType': 'APPL', 'CFBundleVersion': '1', 'CFBundleShortVersionString': '1',
        'LSUIElement': True, 'LSMinimumSystemVersion': '13.0'}))
    transport = ROOT / 'userspace/BigSurfVA/input/bva_capture_transport'
    objects = []
    for name in ('bva_capture_transport', 'bva_capture_mach'):
        obj = macos.parent.parent.parent / (name + '.o')
        subprocess.run(['xcrun', 'clang', '-O2', '-Wall', '-Wextra', '-Werror', '-target', 'x86_64-apple-macos13.0',
                        '-c', str(transport.parent / (name + '.c')), '-o', str(obj)], check=True)
        objects.append(str(obj))
    subprocess.run(['xcrun', 'swiftc', '-O', '-target', 'x86_64-apple-macos13.0',
                    '-import-objc-header', str(transport.with_suffix('.h')), str(SOURCE), *objects, '-lbsm',
                    '-o', str(macos / 'BigSurfGUI')], check=True)
    subprocess.run(['codesign', '--force', '--sign', identity, '--identifier', BUNDLE_ID, str(app)], check=True)
    print(json.dumps({'app': str(app), 'identity': identity}))


def install(args):
    app = APP
    if args[:1] == ['--from'] and len(args) == 2:
        app = Path(args[1]).resolve() / APP.name
    elif args:
        die('install [--from DIR]')
    if not (app / 'Contents' / 'MacOS' / 'BigSurfGUI').exists():
        die(f'no {app}: run build first')
    tar = subprocess.run(['tar', '-C', str(app.parent), '-cf', '-', app.name], capture_output=True, check=True).stdout
    home = ssh('printf %s "$HOME"').stdout.decode()
    agent = plistlib.dumps({'Label': LABEL, 'ProgramArguments': [f'{home}/{REMOTE_BIN}', 'serve'],
                            'RunAtLoad': True, 'KeepAlive': True, 'LimitLoadToSessionType': 'Aqua'})
    ssh('mkdir -p ~/Applications ~/Library/LaunchAgents && rm -rf ~/' + REMOTE_APP + ' && tar -C ~/Applications -xf -', data=tar)
    ssh(f'cat > ~/Library/LaunchAgents/{LABEL}.plist', data=agent)
    ssh(f'launchctl bootout gui/$(id -u)/{LABEL} 2>/dev/null; sleep 1; '
        f'launchctl bootstrap gui/$(id -u) ~/Library/LaunchAgents/{LABEL}.plist')
    print(ssh(f'sleep 1; ~/{REMOTE_BIN} status', check=False).stdout.decode().strip() or 'installed; server not answering yet')


KEYBOARD = ('key', 'type')
TARGETED = KEYBOARD + ('move', 'click', 'drag', 'drag-paced', 'scroll')


def request(args):
    """The helper's arguments: --app NAME / --any moved to the front, so a helper that predates them
    answers 'unknown command --app' instead of ignoring the target and posting to whatever is frontmost.
    key and type without a target are refused here as the helper refuses them."""
    target, rest, i = [], [], 0
    while i < len(args):
        if args[i] in ('--app', '--any'):
            if target:
                raise ValueError('give one --app or --any')
            if args[i] == '--any':
                target, i = ['--any'], i + 1
                continue
            if i + 1 >= len(args) or not args[i + 1]:
                raise ValueError('--app needs NAME, BUNDLE_ID or PID')
            target, i = ['--app', args[i + 1]], i + 2
        else:
            rest.append(args[i])
            i += 1
    if rest and rest[0] in KEYBOARD and not target:
        raise ValueError(f'{rest[0]} needs --app NAME|BUNDLE_ID|PID (the application that must be frontmost) or --any '
                         '(whatever is frontmost is intended: the login window, system-wide shortcuts)')
    if target and (not rest or rest[0] not in TARGETED):
        raise ValueError('--app and --any apply to ' + ', '.join(TARGETED))
    return target + rest


def remote(args):
    return ssh('~/' + REMOTE_BIN + ' ' + ' '.join(shlex.quote(a) for a in args), check=False,
               timeout=150 if args[:1] == ['capture-encode'] else 120)


def document_windows(windows, app, title=None):
    """APP's document windows in a `windows` reply: layer 0 (not a menu, panel or the menu bar extra), at least
    200x150 points, the title containing `title` when given."""
    out = []
    for w in windows:
        frame = w.get('frame') or [0, 0, 0, 0]
        if (w.get('owner') == app and w.get('layer') == 0 and len(frame) == 4 and frame[2] >= 200 and frame[3] >= 150
                and (title is None or title in (w.get('name') or ''))):
            out.append(w)
    return out


def play_ready(windows, status, app, title=None):
    """(ready, why not) for sending play to APP: the session unlocked, a document window of APP, APP frontmost."""
    if status.get('locked'):
        return False, 'window not ready: the session is locked'
    if not document_windows(windows, app, title):
        return False, f'window not ready: {app} has no document window' + (f' titled *{title}*' if title else '')
    if status.get('frontmost') != app:
        return False, f"window not ready: frontmost is {status.get('frontmost') or 'nothing'}, not {app}"
    return True, ''


def play(args, call=None, clock=time.monotonic, sleep=time.sleep, poll=0.5):
    """play APP [--title TEXT] [--wait S] [--for N] -> (reply dict, exit code). `call(args)` runs a helper command
    and returns its JSON reply (the tests pass their own)."""
    if call is None:
        def call(a):
            r = remote(a)
            try:
                return json.loads(r.stdout.decode() or '{}')
            except ValueError:
                return {'ok': False, 'error': 'helper reply is not JSON: ' + r.stdout.decode(errors='replace')[:200]}
    if not args or args[0].startswith('--'):
        raise ValueError('play APP [--title TEXT] [--wait S] [--for N]')
    app, title, wait, hold, i = args[0], None, 20.0, 0.0, 1
    while i < len(args):
        if args[i] not in ('--title', '--wait', '--for') or i + 1 >= len(args):
            raise ValueError('play APP [--title TEXT] [--wait S] [--for N]')
        if args[i] == '--title':
            title = args[i + 1]
        else:
            v = float(args[i + 1])
            if v < 0:
                raise ValueError(args[i] + ' takes a number of seconds >= 0')
            wait, hold = (v, hold) if args[i] == '--wait' else (wait, v)
        i += 2
    start, ready_once, why = clock(), False, 'window not ready: never polled'
    while True:
        status, listed = call(['status']), call(['windows'])
        ready, why = play_ready(listed.get('windows') or [], status, app, title)
        if ready and ready_once:
            break
        ready_once = ready
        if clock() - start >= wait:
            mine = [w for w in listed.get('windows') or [] if w.get('owner') == app]
            return {'ok': False, 'error': why if not ready else 'window not ready: not stable over two polls', 'sent': False,
                    'waited_s': round(clock() - start, 2), 'windows': mine}, 1
        sleep(poll)
    waited = round(clock() - start, 2)
    reply = call(request(['key', '49', '--app', app]))
    reply['waited_s'] = waited
    reply['window'] = (document_windows(listed.get('windows') or [], app, title)[0].get('name') or '')
    if not reply.get('sent'):
        return reply, 1
    if hold:
        sleep(hold)
        reply['played_s'] = hold
    return reply, 0


def helper_call(a):
    r = remote(a)
    try:
        return json.loads(r.stdout.decode() or '{}')
    except ValueError:
        return {'ok': False, 'error': 'helper reply is not JSON: ' + r.stdout.decode(errors='replace')[:200]}


# Never quit, whatever their policy: the desktop and the system UI. Finder's windows are closed instead.
FINDER = 'com.apple.finder'
SYSTEM_UI = {FINDER, BUNDLE_ID, 'com.apple.dock', 'com.apple.systemuiserver', 'com.apple.controlcenter',
             'com.apple.notificationcenterui', 'com.apple.loginwindow', 'com.apple.WindowManager', 'com.apple.Spotlight',
             'com.apple.wallpaper.agent', 'com.apple.TextInputMenuAgent', 'com.apple.TextInputSwitcher'}
QUIT_RC = {'empty': 0, 'error': 1, 'refused': 2, 'not-empty': 3}
QUIT_USAGE = ('quit-user-apps [--keep NAME|BUNDLE_ID]... [--relaunched NAME|BUNDLE_ID] [--park-relaunched] [--wait S] [--settle S] '
              '[--ready S]')


def normal_window(w):
    """A window the scene counts as an application's: layer 0, drawn (alpha > 0), at least 200x150 points."""
    f = w.get('frame') or [0, 0, 0, 0]
    return (w.get('layer') == 0 and (w.get('alpha', 1) or 0) > 0 and len(f) == 4 and f[2] >= 200 and f[3] >= 150)


def app_label(a):
    return '%s (%s, pid %s)' % (a.get('name') or '?', a.get('bundle_id') or 'no bundle id', a.get('pid'))


def matches(spec, a):
    s = spec.lower()
    return s in ((a.get('name') or '').lower(), (a.get('bundle_id') or '').lower()) or s == str(a.get('pid'))


def select_apps(apps, windows_all, keep=(), relaunched='TextEdit'):
    """Which running applications quit-user-apps acts on, from an `apps` and a `windows all` reply:
    quit: regular applications other than Finder, this helper and KEEP, and accessory applications that own a
    normal window on the current space (on screen); relaunched: the one of those the workload starts again (its
    windows are closed before its quit, so nothing comes back at the relaunch); close_finder: Finder's pid when it has
    a normal window on screen; kept: regular applications left running; reported: accessory applications with normal
    windows off screen (another space, minimized or ordered out: the away scene marker sees the visited space)."""
    onscreen, offscreen = {}, {}
    for w in windows_all:
        if normal_window(w):
            (onscreen if w.get('onscreen') else offscreen).setdefault(w.get('pid'), []).append(w)
    out = {'quit': [], 'relaunched': None, 'close_finder': None, 'kept': [], 'reported': []}
    for a in apps:
        if a.get('self') or a.get('bundle_id') == BUNDLE_ID:
            continue
        pid = a.get('pid')
        if a.get('bundle_id') == FINDER:
            if pid in onscreen:
                out['close_finder'] = pid
            continue
        if any(matches(k, a) for k in keep):
            if a.get('policy') == 'regular' or pid in onscreen:
                out['kept'].append(a)
            continue
        if a.get('bundle_id') in SYSTEM_UI:
            continue
        if a.get('policy') == 'regular' or (a.get('policy') == 'accessory' and pid in onscreen):
            out['quit'].append(a)
            if relaunched and matches(relaunched, a):
                out['relaunched'] = a
        elif a.get('policy') == 'accessory' and pid in offscreen:
            out['reported'].append({**a, 'offscreen_windows': len(offscreen[pid])})
    return out


def scene_of(windows):
    """sceneInventory of the helper (the workload's scene marker) from a `windows` reply: drawn layer-0 windows per
    owner (any size) and the drawn windows of other layers."""
    owners, others = {}, 0
    for w in windows:
        if (w.get('alpha', 1) or 0) <= 0:
            continue
        if w.get('layer') == 0:
            owners[w.get('owner') or '?'] = owners.get(w.get('owner') or '?', 0) + 1
        else:
            others += 1
    return {'windows': sum(owners.values()), 'owners': owners, 'other_layers': others}


def close_all(call, pid, label, limit=40):
    """Presses the close button of PID's windows one at a time (close-window) until it has none on this space.
    Returns None, or why it stopped: a window that stays open (a save sheet is left for the owner) or a refusal."""
    for _ in range(limit):
        r = call(['close-window', str(pid)])
        if r.get('ok') is False and 'has no window' in (r.get('error') or ''):
            return None
        if r.get('ok') is False or not r.get('gone'):
            # Accessibility's main window is not always a window CoreGraphics lists: after login Finder can answer with
            # an untitled window that has no close button while no normal Finder window is on screen. The scene only
            # needs no normal window of PID on screen, so a refusal counts only while CoreGraphics still lists one.
            left = [w for w in call(['windows', 'all']).get('windows') or []
                    if w.get('pid') == pid and w.get('onscreen') and normal_window(w)]
            if not left:
                return None
            return '%s: %s' % (label, r.get('error') or 'window "%s" still open' % r.get('window', ''))
    return '%s: still has windows after %d closes' % (label, limit)


PARK_PENDING, PARK_FOR = 'did not minimize', 20.0


def park_relaunched(call, pid, clock, sleep):
    """park-windows PID, asked again while a minimize is still pending (the helper waits 2 s per call by AXMinimized;
    early after login the window server needs longer). The helper keeps the windows it already parked, so a repeat
    only waits for them (restore-windows restores every one). Returns the last reply."""
    start = clock()
    while True:
        r = call(['park-windows', str(pid)])
        if (r.get('ok') and 'parked' in r) or PARK_PENDING not in (r.get('error') or '') or clock() - start >= PARK_FOR:
            return r
        sleep(0.5)


def quit_user_apps(args, call=None, clock=time.monotonic, sleep=time.sleep):
    """quit-user-apps -> (reply, exit code). Quits the console user's applications by bundle id/pid with their own Quit
    (the helper's `quit`, NSRunningApplication.terminate: the quit Apple event), never a force quit and never a key.
    Exit 0 when the current space then shows no application window; 2 when an application did not quit within --wait
    (it stays running, its sheet or dialog stays up, its name is in `refused`); 3 when windows remain; 1 on errors."""
    call = call or helper_call
    park = False
    keep, relaunched, wait, settle, ready, i = [], 'TextEdit', 15.0, 10.0, 90.0, 0
    while i < len(args):
        if args[i] == '--park-relaunched':
            park = True
            i += 1
            continue
        if i + 1 >= len(args) or args[i] not in ('--keep', '--relaunched', '--wait', '--settle', '--ready'):
            raise ValueError(QUIT_USAGE)
        v = args[i + 1]
        if args[i] == '--keep':
            keep += [k for k in v.split(',') if k]
        elif args[i] == '--relaunched':
            relaunched = v if v not in ('', 'none') else None
        else:
            n = float(v)
            if not 0 <= n <= 600 or (args[i] == '--wait' and not 0 < n <= 120):
                raise ValueError(args[i] + ' out of range')
            wait, settle, ready = (n, settle, ready) if args[i] == '--wait' else (
                (wait, n, ready) if args[i] == '--settle' else (wait, settle, n))
        i += 2
    reply = {'quit': [], 'refused': [], 'kept': [], 'reported': [], 'closed': [], 'fresh': [], 'keep': keep,
             'relaunched': relaunched}
    if park:
        reply['parked'] = []
    start = clock()
    while True:
        status = call(['status'])
        if status.get('ok') is not False and 'locked' in status:
            break
        if clock() - start >= ready:
            reply['error'] = 'the helper did not answer within %g s: %s' % (ready, status.get('error') or status)
            return reply, QUIT_RC['error']
        sleep(3)
    if status.get('locked'):
        reply['error'] = 'the session is locked: nothing quit (a save sheet under the lock shield cannot be seen)'
        return reply, QUIT_RC['error']
    if not status.get('accessibility'):
        reply['error'] = 'the helper has no Accessibility grant: sheets and windows cannot be read; nothing quit'
        return reply, QUIT_RC['error']
    done = set()
    for rnd in range(3):
        apps, listed = call(['apps']), call(['windows', 'all'])
        if 'apps' not in apps or 'windows' not in listed:
            reply['error'] = 'helper: %s' % (apps.get('error') or listed.get('error'))
            return reply, QUIT_RC['error']
        sel = select_apps(apps['apps'], listed['windows'], keep, relaunched)
        reply['kept'], reply['reported'] = [app_label(a) for a in sel['kept']], [
            '%s: %d window(s) off screen' % (app_label(a), a['offscreen_windows']) for a in sel['reported']]
        if sel['close_finder'] is not None and 'finder' not in done:
            done.add('finder')
            why = close_all(call, sel['close_finder'], 'Finder')
            reply['closed'].append('Finder' if why is None else why)
            if why:
                reply['refused'].append(why)
        todo = [a for a in sel['quit'] if a.get('pid') not in done]
        if not todo:
            break
        for a in todo:
            done.add(a.get('pid'))
            if sel['relaunched'] is a:
                if park:
                    r = park_relaunched(call, a.get('pid'), clock, sleep)
                    if r.get('ok') and 'parked' in r:
                        reply['parked'].append({'pid': a['pid'], 'windows': r['parked']})
                        continue
                    if PARK_PENDING not in (r.get('error') or ''):
                        reply['refused'].append('%s: %s' % (a.get('name'), r.get('error') or r))
                        continue
                    reply['fresh'].append('%s: a window still minimizing after %g s; quit instead (relaunched fresh)'
                                          % (a.get('name'), PARK_FOR))
                else:
                    why = close_all(call, a.get('pid'), a.get('name') or '?')
                    if why:
                        reply['refused'].append(why)
                        continue
                    reply['closed'].append(a.get('name'))
                    left = [w for w in call(['windows', 'all']).get('windows') or []
                            if w.get('pid') == a.get('pid') and normal_window(w)]
                    if left:
                        # #118: the login reopens TextEdit with windows on other spaces (Stage Manager sets). They are
                        # quit with it; the workload's `open -F` relaunch restores none of them.
                        reply['fresh'].append('%s: %d window(s) on another space or minimized, quit with it '
                                              '(relaunched fresh)' % (a.get('name'), len(left)))
            r = call(['quit', str(a.get('pid')), '%g' % wait])
            if r.get('exited') or (r.get('ok') is False and r.get('running') is False):
                reply['quit'].append(app_label(a))
            else:
                reply['refused'].append('%s: %s' % (app_label(a), r.get('error') or 'did not exit'))
        if settle:
            sleep(settle)   # an application the login is still reopening shows up in the next round
    windows = call(['windows'])
    if 'windows' not in windows:
        reply['error'] = 'helper: %s' % windows.get('error')
        return reply, QUIT_RC['error']
    scene = scene_of(windows['windows'])
    reply['scene'] = scene
    owners = ', '.join('%s %d' % kv for kv in sorted(scene['owners'].items()))
    reply['scene_line'] = 'Scene: %s (home %d windows (%s), %d other%s).' % (
        'empty desktop' if not scene['windows'] else 'not empty', scene['windows'], owners or 'none', scene['other_layers'],
        '; off screen: ' + '; '.join(reply['reported']) if reply['reported'] else '')
    if reply['refused']:
        reply['error'] = 'not quit: ' + '; '.join(reply['refused'])
        return reply, QUIT_RC['refused']
    if scene['windows']:
        reply['error'] = 'application windows remain on this space: ' + owners
        return reply, QUIT_RC['not-empty']
    return reply, QUIT_RC['empty']


def main():
    args = sys.argv[1:]
    if not args or args[0] in ('-h', '--help'):
        print(__doc__)
        return
    if args[0] == 'build':
        return build(args[1:])
    if args[0] == 'install':
        return install(args[1:])
    if args[0] == 'screenshot':
        if len(args) != 2:
            die('screenshot LOCAL.png')
        path = '/tmp/bigsurf-gui-shot.png'
        result = remote(['screenshot', path])
        sys.stdout.write(result.stdout.decode())
        if result.returncode:
            sys.exit(result.returncode)
        Path(args[1]).write_bytes(ssh(f'cat {path} && rm -f {path}').stdout)
        return
    if args[0] == 'play':
        try:
            reply, rc = play(args[1:])
        except ValueError as e:
            reply, rc = {'ok': False, 'error': str(e), 'sent': False}, 1
        print(json.dumps(reply))
        sys.exit(rc)
    if args[0] == 'quit-user-apps':
        try:
            reply, rc = quit_user_apps(args[1:])
        except ValueError as e:
            reply, rc = {'ok': False, 'error': str(e)}, QUIT_RC['error']
        reply['ok'] = rc == 0
        print(json.dumps(reply))
        if 'scene_line' in reply:
            print(reply['scene_line'], file=sys.stderr)
        sys.exit(rc)
    try:
        args = request(args)
    except ValueError as e:
        print(json.dumps({'ok': False, 'error': str(e), 'sent': False}))
        sys.exit(1)
    result = remote(args)
    sys.stdout.write(result.stdout.decode())
    sys.stderr.write(result.stderr.decode())
    sys.exit(result.returncode)


if __name__ == '__main__':
    main()
