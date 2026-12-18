#!/usr/bin/env python3
"""Apply or check BigSurfXe's anchored fork edits on a work copy of the vendored sources.

The edits live in kexts/BigSurfXe/fork_edits.py (data, loaded with runpy). The work root is the directory that
holds the kext-relative trees (vendor/, shim/), i.e. <work>/src of a build. Run with python3 -I.

  apply   every anchor must occur exactly its asserted number of times and no edit may already be present; all
          files are computed in memory first, so a miss anywhere leaves every file untouched; each file is then
          rewritten atomically (temporary file + rename)
  check   read-only presence report: every edit's new text is present its asserted number of times and the old
          text is gone (T-FORK)
  survey  read-only anchor counts on pristine sources: a work root, or --refs (refs/ checkouts, read as data)

Each command prints a JSON list of {"check", "pass", "details"} records, one per edit id, and exits 0 when all
pass, 1 when a check fails, 2 on a fatal input error (anchor miss in apply, malformed edit table, bad path).
"""

import argparse
import json
import os
import re
import runpy
import sys
from collections import namedtuple
from pathlib import Path, PurePosixPath

ROOT = Path(__file__).resolve().parents[1]
DEFAULT_EDITS = ROOT / 'kexts/BigSurfXe/fork_edits.py'

Edit = namedtuple('Edit', 'id path old new count reason source')
Cut = namedtuple('Cut', 'id path start end replacement reason source')

ID_RE = re.compile(r'^[A-Z][A-Z0-9]*(-[A-Z0-9]+)*$')
TOP_DIRS = ('vendor', 'shim')

# Where survey --refs finds the pristine file for a kext-relative path. The shim maps to the pre-series NullMoth
# checkout (d96eaca); the vendored shim has NullMoth-Xe 0001-0050 applied, so a shim count from refs is only
# indicative for files those patches touch.
REFS_LAYOUT = (
    ('vendor/linux-6.14/', 'linux-6.14/'),
    ('vendor/drm-kmod/', 'drm-kmod/'),
    ('vendor/freebsd-src/', 'freebsd-src/'),
    ('shim/nullmoth/', 'nullmoth-gpuport/gpu-port/xkpi/'),
)


class ForkError(Exception):
    """A fatal input error: malformed table, unsafe path, missing file, or an anchor that does not match."""


def marker(edit_id):
    return '/* BigSurf %s:' % edit_id


def _text_fields(e):
    return ('old', 'new') if isinstance(e, Edit) else ('start', 'end', 'replacement')


def _validate(edits):
    if not isinstance(edits, (list, tuple)) or not edits:
        raise ForkError('EDITS must be a non-empty list')
    id_path = {}
    seen = set()
    last_id = None
    for n, e in enumerate(edits):
        where = 'EDITS[%d]' % n
        if not isinstance(e, (Edit, Cut)):
            raise ForkError('%s: not an Edit or Cut' % where)
        if not isinstance(e.id, str) or not ID_RE.match(e.id):
            raise ForkError('%s: bad id %r' % (where, e.id))
        where = '%s (%s)' % (where, e.id)
        for f in _text_fields(e) + ('path', 'reason', 'source'):
            v = getattr(e, f)
            if not isinstance(v, str) or not v:
                raise ForkError('%s: %s must be a non-empty string' % (where, f))
        if '\n' in e.reason:
            raise ForkError('%s: reason must be one line' % where)
        p = PurePosixPath(e.path)
        if (p.is_absolute() or '\\' in e.path or p.as_posix() != e.path or '..' in p.parts or '.' in p.parts
                or len(p.parts) < 2 or p.parts[0] not in TOP_DIRS):
            raise ForkError('%s: path %r must be a normalized kext-relative path under %s'
                            % (where, e.path, '/ or '.join(TOP_DIRS) + '/'))
        if id_path.setdefault(e.id, e.path) != e.path:
            raise ForkError('%s: one id must stay in one file (%s, %s)' % (where, id_path[e.id], e.path))
        if e.id != last_id and e.id in {x.id for x in edits[:n]}:
            raise ForkError('%s: rows of one id must be adjacent' % where)
        last_id = e.id
        if isinstance(e, Edit):
            if type(e.count) is not int or e.count < 1:
                raise ForkError('%s: count must be an int >= 1' % where)
            if e.old == e.new:
                raise ForkError('%s: old and new are equal' % where)
            body = e.new
            key = (e.path, 'edit', e.old)
        else:
            if e.start == e.end:
                raise ForkError('%s: start and end are equal' % where)
            body = e.replacement
            key = (e.path, 'cut', e.start)
        if marker(e.id) not in body:
            raise ForkError('%s: new text lacks the marker %r' % (where, marker(e.id) + ' ... */'))
        if key in seen:
            raise ForkError('%s: duplicate anchor in %s' % (where, e.path))
        seen.add(key)
    return list(edits)


def load(edits_py):
    """Load and validate the edit table; raises ForkError."""
    try:
        g = runpy.run_path(str(edits_py), init_globals={'Edit': Edit, 'Cut': Cut})
    except ForkError:
        raise
    except Exception as exc:  # a broken table is an input error, reported with its cause
        raise ForkError('cannot load %s: %s: %s' % (edits_py, type(exc).__name__, exc)) from exc
    if 'EDITS' not in g:
        raise ForkError('%s defines no EDITS' % edits_py)
    return _validate(g['EDITS'])


def _resolve(root, rel):
    """The file for a kext-relative path, refusing anything that leaves root (symlinks included)."""
    path = root.joinpath(*PurePosixPath(rel).parts)
    probe = root
    for part in PurePosixPath(rel).parts:
        probe = probe / part
        if probe.is_symlink():
            raise ForkError('%s: symlinks are refused (%s)' % (rel, probe))
    real = Path(os.path.realpath(path))
    if root != real and root not in real.parents:
        raise ForkError('%s: resolves outside the work root' % rel)
    if not path.is_file():
        raise ForkError('%s: no such file under %s' % (rel, root))
    return path


def _read(path, rel):
    try:
        return path.read_bytes().decode('utf-8')
    except UnicodeDecodeError as exc:
        raise ForkError('%s: not UTF-8 (%s)' % (rel, exc)) from exc


def _line(text, needle):
    i = text.find(needle)
    return text.count('\n', 0, i) + 1 if i >= 0 else None


def _root(work_root):
    root = Path(os.path.realpath(work_root))
    if not root.is_dir():
        raise ForkError('work root %s is not a directory' % work_root)
    return root


def _group(edits):
    """[(id, path, [rows])] in table order."""
    out = []
    for e in edits:
        if out and out[-1][0] == e.id:
            out[-1][2].append(e)
        else:
            out.append((e.id, e.path, [e]))
    return out


def _apply_one(text, e):
    """Return (new text, anchor record) or raise ForkError."""
    if isinstance(e, Edit):
        n = text.count(e.old)
        if n != e.count:
            raise ForkError('%s: %s: anchor occurs %d times, expected %d: %r'
                            % (e.id, e.path, n, e.count, e.old[:80]))
        if text.count(e.new) != 0:
            raise ForkError('%s: %s: already applied (new text present)' % (e.id, e.path))
        rec = {'kind': 'edit', 'count': n, 'line': _line(text, e.old)}
        text = text.replace(e.old, e.new)
        if text.count(e.new) < e.count:
            raise ForkError('%s: %s: new text present %d times after the edit, expected >= %d'
                            % (e.id, e.path, text.count(e.new), e.count))
        return text, rec
    s, t = text.count(e.start), text.count(e.end)
    if s != 1 or t != 1:
        raise ForkError('%s: %s: cut anchors occur %d and %d times, expected 1 and 1' % (e.id, e.path, s, t))
    i, j = text.index(e.start), text.index(e.end)
    if not i < j:
        raise ForkError('%s: %s: cut end precedes its start' % (e.id, e.path))
    if text.count(e.replacement) != 0:
        raise ForkError('%s: %s: already applied (replacement present)' % (e.id, e.path))
    rec = {'kind': 'cut', 'count': 1, 'line': _line(text, e.start), 'end_line': _line(text, e.end),
           'removed_lines': text.count('\n', i, j)}
    return text[:i] + e.replacement + text[j:], rec


def _write_atomic(path, text):
    tmp = path.with_name(path.name + '.fork-xe-tmp')
    try:
        with open(tmp, 'xb') as f:
            f.write(text.encode('utf-8'))
            f.flush()
            os.fsync(f.fileno())
        os.chmod(tmp, path.stat().st_mode & 0o7777)
        os.replace(tmp, path)
    except BaseException:
        if tmp.exists():
            tmp.unlink()
        raise


def apply(edits_py, work_root):
    """Apply every edit to the tree under work_root. Raises ForkError (nothing written) on any mismatch."""
    edits = load(edits_py)
    root = _root(work_root)
    texts = {}
    order = []
    results = []
    for eid, rel, rows in _group(edits):
        if rel not in texts:
            texts[rel] = _read(_resolve(root, rel), rel)
            order.append(rel)
        anchors = []
        for e in rows:
            texts[rel], rec = _apply_one(texts[rel], e)
            anchors.append(rec)
        results.append({'check': 'T-FORK', 'pass': True,
                        'details': {'id': eid, 'path': rel, 'action': 'applied', 'anchors': anchors}})
    for rel in order:
        _write_atomic(_resolve(root, rel), texts[rel])
    return results


def _check_one(text, e):
    if isinstance(e, Edit):
        got_new = text.count(e.new)
        got_old = text.count(e.old)
        want_old = e.count * e.new.count(e.old)
        ok = got_new == e.count and got_old == want_old
        return ok, {'kind': 'edit', 'new': got_new, 'new_expected': e.count, 'old': got_old,
                    'old_expected': want_old, 'line': _line(text, e.new)}
    got_rep = text.count(e.replacement)
    got_start = text.count(e.start)
    want_start = e.replacement.count(e.start)
    got_end = text.count(e.end)
    want_end = 1 + e.replacement.count(e.end)
    ok = got_rep == 1 and got_start == want_start and got_end == want_end
    if ok:
        ok = text.index(e.replacement) + len(e.replacement) == text.index(e.end, text.index(e.replacement))
    return ok, {'kind': 'cut', 'replacement': got_rep, 'start': got_start, 'start_expected': want_start,
                'end': got_end, 'end_expected': want_end, 'line': _line(text, e.replacement)}


def check(edits_py, work_root):
    """Presence report for an edited tree; never writes. Missing files are failures, not errors."""
    edits = load(edits_py)
    root = _root(work_root)
    results = []
    for eid, rel, rows in _group(edits):
        try:
            text = _read(_resolve(root, rel), rel)
        except ForkError as exc:
            results.append({'check': 'T-FORK', 'pass': False,
                            'details': {'id': eid, 'path': rel, 'action': 'check', 'error': str(exc)}})
            continue
        marks = text.count(marker(eid))
        anchors = []
        ok = True
        for e in rows:
            good, rec = _check_one(text, e)
            ok = ok and good
            anchors.append(rec)
        results.append({'check': 'T-FORK', 'pass': ok and marks > 0,
                        'details': {'id': eid, 'path': rel, 'action': 'check', 'markers': marks,
                                    'anchors': anchors}})
    return results


def _survey_one(text, e):
    if isinstance(e, Edit):
        n = text.count(e.old)
        return n == e.count, {'kind': 'edit', 'count': n, 'expected': e.count, 'line': _line(text, e.old)}
    s, t = text.count(e.start), text.count(e.end)
    ok = s == 1 and t == 1 and text.index(e.start) < text.index(e.end)
    return ok, {'kind': 'cut', 'count': s, 'end_count': t, 'expected': 1,
                'line': _line(text, e.start), 'end_line': _line(text, e.end)}


def survey(edits_py, work_root=None, refs_root=None):
    """Anchor counts on pristine sources, each anchor counted on the unedited file. Never writes."""
    edits = load(edits_py)
    if (work_root is None) == (refs_root is None):
        raise ForkError('survey needs exactly one of a work root or a refs root')
    root = _root(work_root if work_root is not None else refs_root)
    results = []
    for eid, rel, rows in _group(edits):
        src = rel
        if refs_root is not None:
            src = next((r + rel[len(k):] for k, r in REFS_LAYOUT if rel.startswith(k)), None)
            if src is None:
                raise ForkError('%s: %s has no refs mapping' % (eid, rel))
        try:
            text = _read(_resolve(root, src), src)
        except ForkError as exc:
            results.append({'check': 'T-FORK-ANCHOR', 'pass': False,
                            'details': {'id': eid, 'path': rel, 'source': src, 'error': str(exc)}})
            continue
        anchors = []
        ok = True
        for e in rows:
            good, rec = _survey_one(text, e)
            ok = ok and good
            anchors.append(rec)
        results.append({'check': 'T-FORK-ANCHOR', 'pass': ok,
                        'details': {'id': eid, 'path': rel, 'source': src, 'anchors': anchors}})
    return results


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = parser.add_subparsers(dest='cmd', required=True)
    for name in ('apply', 'check', 'survey'):
        p = sub.add_parser(name)
        p.add_argument('--edits', type=Path, default=DEFAULT_EDITS)
        if name == 'survey':
            g = p.add_mutually_exclusive_group(required=True)
            g.add_argument('--work', type=Path)
            g.add_argument('--refs', type=Path)
        else:
            p.add_argument('--work', type=Path, required=True)
    args = parser.parse_args(argv)
    try:
        if args.cmd == 'apply':
            results = apply(args.edits, args.work)
        elif args.cmd == 'check':
            results = check(args.edits, args.work)
        else:
            results = survey(args.edits, work_root=args.work, refs_root=args.refs)
    except ForkError as exc:
        print('fork-xe: error: %s' % exc, file=sys.stderr)
        return 2
    print(json.dumps(results, indent=1))
    ids = [r['details']['id'] for r in results]
    bad = [r['details']['id'] for r in results if not r['pass']]
    print('fork-xe: %s: %d ids, %d failed%s' % (args.cmd, len(ids), len(bad), (': ' + ' '.join(bad)) if bad else ''),
          file=sys.stderr)
    return 1 if bad else 0


if __name__ == '__main__':
    sys.exit(main())
