#!/usr/bin/env python3
"""surface_doubles.py: device commands that replay output recorded on the Surface, for a helper's host run.

tools/tests/fixtures/surface/ holds NAME.txt, what a command printed on the Surface, and NAME.cmd, that command
line (README.txt there: how they were captured and what was scrubbed). The doubles are fake pmset, ioreg, nvram,
sysctl, setmode, log and launchctl that print the fixture recorded for the exact command line they are called
with, so a helper's parsing meets the real text (macOS 26's quoted `by 'bigsurf-h'`, multi-line ioreg values,
empty output) on the host. Each served fixture is one ledger line,
`surface-double: served fixtures/surface/NAME.txt sha256=...`; `surface.py helper-receipt` accepts only a
host-run log that holds such a line for a fixture file as it is in the tree.

  run --log LOG [--use NAME]... [--unserved-rc N] FILE [ARG...]
        Run the sh helper FILE (`/bin/sh FILE ARG...`) against the doubles and write LOG: the helper's path and
        sha256, its output, the ledger and its exit code. The doubles are first on PATH, and also sit at the
        tools' absolute paths under $SURFACE_DOUBLE_ROOT (.../usr/bin/pmset, .../usr/sbin/ioreg,
        .../Users/Shared/bigsurf-vrr/setmode) for a helper that calls `"$R/usr/bin/pmset"` with
        R=${SURFACE_DOUBLE_ROOT:-}. A command line with no fixture prints `surface-double: no fixture for: ...`
        on stderr, is listed in the ledger as unserved and exits N (default 64): a command that writes (pmset
        schedule, nvram X=Y) has no recording, so the helper's caller picks its exit code here. --use NAME picks
        the fixture when several record the same command line (pmset-g-sched: no events; pmset-g-sched-wake:
        one wake); without it the first by name is served. Exit: the helper's.
        Then: python3 -I tools/surface.py helper-receipt FILE --host-run-log LOG
  tree DIR  write the doubles under DIR (DIR/bin for PATH, and the absolute paths) and print DIR/bin; the caller
        sets SURFACE_DOUBLE_LEDGER to the file the ledger lines go to (stderr without it)
  list      the fixtures and their command lines

A fixture is added by capturing the command once on the Surface (a passive read, during a run that happens
anyway), scrubbing identifiers, and committing NAME.txt with NAME.cmd; never by writing its text by hand.
"""
import argparse
import hashlib
import os
from pathlib import Path
import re
import shlex
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
FIXTURES = ROOT / 'tools/tests/fixtures/surface'
PREFIX = 'surface-double: '
SERVED = re.compile(r'^surface-double: served fixtures/surface/(\S+) sha256=([0-9a-f]{64})$', re.M)
UNSERVED = re.compile(r'^surface-double: unserved (.+)$', re.M)
HELPER = re.compile(r'^surface-double: helper (.+) sha256=([0-9a-f]{64})$', re.M)
# Where macOS keeps a tool whose fixture names it without a path.
HOMES = {'pmset': '/usr/bin', 'log': '/usr/bin', 'ioreg': '/usr/sbin', 'nvram': '/usr/sbin', 'sysctl': '/usr/sbin',
         'launchctl': '/bin'}


def sha256(data):
    return hashlib.sha256(data).hexdigest()


def command_words(line):
    """The words of a fixture's command line: up to its first pipe, without the trailing `# ...` note."""
    lexer = shlex.shlex(line, posix=True, punctuation_chars='|')
    lexer.whitespace_split = True
    words = []
    for word in lexer:
        if word.startswith('|'):
            break
        words.append(word)
    return words


def fixtures(directory=None):
    """[{name, file, words}] for every NAME.txt with a NAME.cmd in DIRECTORY, by name."""
    found = []
    for cmd in sorted((directory or FIXTURES).glob('*.cmd'), key=lambda p: p.stem):
        text = cmd.with_suffix('.txt')
        words = command_words(cmd.read_text())
        if text.is_file() and words:
            found.append({'name': cmd.stem, 'file': text, 'words': words})
    return found


def pick(tool, args, use=(), directory=None):
    """The fixture recorded for `TOOL ARGS...` (a name in USE first, else the first by name), and every command
    line recorded for TOOL."""
    mine = [f for f in fixtures(directory) if os.path.basename(f['words'][0]) == tool]
    exact = [f for f in mine if f['words'][1:] == list(args)]
    chosen = next((f for f in exact if f['name'] in use), exact[0] if exact else None)
    return chosen, sorted({shlex.join(f['words']) for f in mine})


def ledger(line):
    path = os.environ.get('SURFACE_DOUBLE_LEDGER')
    if not path:
        print(PREFIX + line, file=sys.stderr)
        return
    with open(path, 'a') as f:
        f.write(PREFIX + line + '\n')


def replay(tool, args):
    """What a double does: print the fixture for this command line and add it to the ledger."""
    use = [n for n in os.environ.get('SURFACE_DOUBLE_USE', '').split(',') if n]
    chosen, recorded = pick(tool, args, use)
    line = shlex.join([tool] + list(args))
    if chosen is None:
        print(f'{PREFIX}no fixture for: {line} (recorded for {tool}: {"; ".join(recorded) or "nothing"}; '
              f'fixtures in {FIXTURES.relative_to(ROOT)})', file=sys.stderr)
        ledger('unserved ' + line)
        return int(os.environ.get('SURFACE_DOUBLE_UNSERVED_RC', '64'))
    data = chosen['file'].read_bytes()
    ledger(f"served fixtures/surface/{chosen['file'].name} sha256={sha256(data)}")
    sys.stdout.buffer.write(data)
    sys.stdout.flush()
    return 0


def tree(directory):
    """Write one double per recorded tool under DIRECTORY: bin/TOOL, and TOOL at its absolute path. Returns bin."""
    directory = Path(directory).resolve()
    places = {}
    for f in fixtures():
        first = f['words'][0]
        tool = os.path.basename(first)
        home = os.path.dirname(first) if first.startswith('/') else HOMES.get(tool)
        places.setdefault(tool, {'bin'}).update([home.lstrip('/')] if home else [])
    for tool, homes in places.items():
        script = '#!/bin/sh\nexec %s -I %s replay %s "$@"\n' % (
            shlex.quote(sys.executable), shlex.quote(str(Path(__file__).resolve())), shlex.quote(tool))
        for home in homes:
            path = directory / home / tool
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(script)
            path.chmod(0o755)
    return directory / 'bin'


def run(helper, args, log, use=(), unserved_rc=64, timeout=600):
    """Run the sh helper HELPER against the doubles and write its host-run log LOG. Returns the helper's exit code."""
    helper = Path(helper)
    with tempfile.TemporaryDirectory(prefix='surface-doubles-') as tmp:
        bindir = tree(Path(tmp) / 'root')
        book = Path(tmp) / 'ledger'
        book.write_text('')
        env = dict(os.environ, PATH=f"{bindir}{os.pathsep}{os.environ.get('PATH', '/usr/bin:/bin')}",
                   SURFACE_DOUBLE_ROOT=str(bindir.parent), SURFACE_DOUBLE_LEDGER=str(book),
                   SURFACE_DOUBLE_USE=','.join(use), SURFACE_DOUBLE_UNSERVED_RC=str(unserved_rc))
        command = ['/bin/sh', str(helper)] + list(args)
        r = subprocess.run(command, env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=timeout)
        output = r.stdout.decode(errors='replace')
        text = (f'{PREFIX}helper {helper.resolve()} sha256={sha256(helper.read_bytes())}\n'
                f'{PREFIX}command {shlex.join(command)}\n'
                + output + ('' if output.endswith('\n') or not output else '\n')
                + book.read_text() + f'{PREFIX}rc={r.returncode}\n')
    Path(log).write_text(text)
    sys.stdout.write(text)
    return r.returncode


def evidence(log, script_sha256=None, directory=None):
    """What a host-run log LOG shows, for surface.py helper-receipt: ({'fixtures': [{name, sha256}], 'unserved':
    [command line]}, problems). A served line counts only for a fixture file in DIRECTORY whose bytes still have
    the logged hash; a `helper` line (the run command writes one) must name SCRIPT_SHA256."""
    directory = directory or FIXTURES
    served, problems = {}, []
    for name, digest in SERVED.findall(log):
        path = directory / name
        if '/' in name or not path.is_file():
            problems.append(f'the log names {name}, which is not a file in {directory}')
        elif sha256(path.read_bytes()) != digest:
            problems.append(f'{name} has changed since the host run (the log holds sha256 {digest[:12]}); run again')
        else:
            served[name] = digest
    ran = {digest for _, digest in HELPER.findall(log)}
    if script_sha256 and ran and script_sha256 not in ran:
        problems.append('the log is the host run of another version of the script (its `surface-double: helper` '
                        'line holds a different sha256); run this version')
    return ({'fixtures': [{'name': n, 'sha256': d} for n, d in sorted(served.items())],
             'unserved': sorted(set(UNSERVED.findall(log)))}, problems)


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest='command', required=True)
    r = sub.add_parser('run')
    r.add_argument('--log', required=True)
    r.add_argument('--use', action='append', default=[])
    r.add_argument('--unserved-rc', type=int, default=64)
    r.add_argument('--timeout', type=int, default=600)
    r.add_argument('file')
    r.add_argument('args', nargs=argparse.REMAINDER)
    sub.add_parser('tree').add_argument('dir')
    sub.add_parser('list')
    argv = sys.argv[1:] if argv is None else list(argv)
    if len(argv) >= 2 and argv[0] == 'replay':   # a double's own call: every later word belongs to the tool
        return replay(argv[1], argv[2:])
    a = ap.parse_args(argv)
    if a.command == 'run':
        return run(a.file, a.args, a.log, a.use, a.unserved_rc, a.timeout)
    if a.command == 'tree':
        print(tree(a.dir))
        return 0
    for f in fixtures():
        print('%-28s %6d  %s' % (f['name'], f['file'].stat().st_size, shlex.join(f['words'])))
    return 0


if __name__ == '__main__':
    sys.exit(main())
