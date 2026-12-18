"""Field F5 (#876): `field file` / `field sync` (tools/field.py Filer, sync) against a `gh` double that keeps a small
GitHub (issues, project items, sub-issues, milestones) and a fake clock. python3 -I tools/tests/test_field_filing.py"""
import importlib.util
import json
import os
import re
import shutil
import struct
import sys
import tarfile
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
spec = importlib.util.spec_from_file_location('bigsurf_field_filing', ROOT / 'tools/field.py')
field = importlib.util.module_from_spec(spec)
spec.loader.exec_module(field)
REPO = field.REPO

FIELDS = {'Status': ['Todo', 'Done'], 'Lane': ['A Integration', 'D GPU', 'I Audio', 'Backlog'],
          'Area': ['Graphics', 'Media', 'Platform'], 'Priority': ['P1 next', 'P2 later', 'P3 long-term']}
CONFIG = {'categories': {'lag': {'parent': 48, 'lane': 'D GPU', 'area': 'Graphics'},
                         'audio': {'parent': 615, 'lane': 'I Audio', 'area': 'Media'},
                         'crash': {'parent': 34, 'lane': 'A Integration', 'area': 'Platform'},
                         'other': {'parent': None, 'lane': 'Backlog', 'area': 'Platform'}}}


class Kill(Exception):
    """The pass is killed here."""


class Clock:
    def __init__(self, t):
        self.t = t
        self.slept = []

    def now(self):
        return self.t

    def sleep(self, s):
        self.slept.append(s)
        self.t += s


class FakeGitHub:
    """The gh commands tools/field.py issues, over an in-memory repository, releases, and project."""

    def __init__(self, clock):
        self.clock = clock
        self.issues = {48: {'title': 'Lane D', 'body': '', 'milestone': None},
                       615: {'title': 'Audio', 'body': '', 'milestone': 15},
                       34: {'title': 'Lane A', 'body': '', 'milestone': 3}}
        self.milestones = {15: ('1.9', 'open'), 3: ('1.2', 'closed')}
        self.items = {}            # issue -> {field: option name}
        self.parents = {}          # issue -> parent
        self.releases = {}         # (repo, tag) -> {'prerelease': bool, 'notes': str, 'assets': {name: bytes}}
        self.writes = []           # (time, argv)
        self.offline = False
        self.offline_on_release = False
        self.rate_limit = 0        # the next n writes answer with a secondary rate limit
        self.kill_after_create = False
        self.next = 900

    def _issue_json(self, n):
        i = self.issues[n]
        ms = i['milestone']
        return {'id': 10_000 + n, 'number': n, 'title': i['title'], 'body': i['body'],
                'milestone': {'number': ms, 'title': self.milestones[ms][0], 'state': self.milestones[ms][1]} if ms else None}

    def run(self, argv, stdin=None):
        assert argv[0] == 'gh'
        a = argv[1:]
        if self.offline or (self.offline_on_release and a[:1] == ['release']):
            return 1, '', 'error connecting to api.github.com'
        write = (a[:2] in (['issue', 'create'], ['issue', 'edit'], ['project', 'item-add'], ['project', 'item-edit'],
                           ['release', 'create'], ['release', 'upload'])
                 or a[:3] == ['api', '-X', 'POST'])
        if write:
            if self.rate_limit:
                self.rate_limit -= 1
                return 1, '', 'HTTP 403: You have exceeded a secondary rate limit.'
            self.writes.append((self.clock.t, a))
        ok = lambda obj: (0, json.dumps(obj), '')
        if a[:2] == ['release', 'view']:
            tag = a[2]
            repo = a[a.index('-R') + 1] if '-R' in a else REPO
            rel = self.releases.get((repo, tag))
            if rel is None:
                return 1, '', 'release not found'
            return ok({'tagName': tag, 'isPrerelease': rel['prerelease'],
                       'assets': [{'name': k, 'size': len(v)} for k, v in sorted(rel['assets'].items())]})
        if a[:2] == ['release', 'create']:
            tag = a[2]
            repo = a[a.index('-R') + 1] if '-R' in a else REPO
            notes = a[a.index('--notes') + 1] if '--notes' in a else ''
            self.releases[(repo, tag)] = {'prerelease': '--prerelease' in a, 'notes': notes, 'assets': {}}
            return 0, f'https://github.com/{repo}/releases/tag/{tag}\n', ''
        if a[:2] == ['release', 'upload']:
            tag = a[2]
            tar_path = Path(a[3])
            repo = a[a.index('-R') + 1] if '-R' in a else REPO
            rel = self.releases.get((repo, tag))
            if rel is None:
                return 1, '', 'release not found'
            rel['assets'][tar_path.name] = tar_path.read_bytes()
            return 0, '', ''
        if a[:2] == ['release', 'download']:
            tag = a[2]
            repo = a[a.index('-R') + 1] if '-R' in a else REPO
            pat = a[a.index('-p') + 1]
            dest = Path(a[a.index('-D') + 1])
            rel = self.releases.get((repo, tag))
            if rel is None or pat not in rel['assets']:
                return 1, '', f'no assets matching {pat}'
            dest.mkdir(parents=True, exist_ok=True)
            (dest / pat).write_bytes(rel['assets'][pat])
            return 0, '', ''
        if a[:2] == ['project', 'view']:
            return ok({'id': 'PVT_test'})
        if a[:2] == ['project', 'field-list']:
            return ok({'fields': [{'name': f, 'id': 'F_' + f, 'options': [{'name': o, 'id': f'O_{f}_{o}'} for o in opts]}
                                  for f, opts in FIELDS.items()]})
        if a[:2] == ['issue', 'list']:
            return ok([{'number': n, 'title': i['title'], 'body': i['body']} for n, i in sorted(self.issues.items())
                       if 'Field signature' in i['body'] and not i.get('closed')])
        if a[:2] == ['issue', 'view']:
            return ok({'body': self.issues[int(a[2])]['body']})
        if a[:2] == ['issue', 'create']:
            n = self.next
            self.next += 1
            self.issues[n] = {'title': a[a.index('--title') + 1], 'body': stdin, 'milestone': None}
            if self.kill_after_create:
                self.kill_after_create = False
                raise Kill('after gh issue create, before state.json')
            return 0, f'https://github.com/{REPO}/issues/{n}\n', ''
        if a[:2] == ['issue', 'edit']:
            n = int(a[2])
            if '--body-file' in a:
                self.issues[n]['body'] = stdin
            if '--milestone' in a:
                title = a[a.index('--milestone') + 1]
                self.issues[n]['milestone'] = next(k for k, v in self.milestones.items() if v[0] == title)
            return 0, '', ''
        if a[:2] == ['project', 'item-add']:
            n = int(a[a.index('--url') + 1].rsplit('/', 1)[1])
            self.items.setdefault(n, {})
            return ok({'id': f'PVTI_{n}'})
        if a[:2] == ['project', 'item-edit']:
            n = int(a[a.index('--id') + 1].split('_')[1])
            f = a[a.index('--field-id') + 1][2:]
            o = a[a.index('--single-select-option-id') + 1]
            name = next(x for x in FIELDS[f] if f'O_{f}_{x}' == o)
            self.items[n][f] = name
            return 0, '', ''
        if a[:3] == ['api', '-X', 'POST']:
            m = re.fullmatch(rf'repos/{REPO}/issues/(\d+)/sub_issues', a[3])
            sub = int(a[a.index('-F') + 1].split('=')[1]) - 10_000
            if sub in self.parents:
                return 1, '', 'HTTP 422: issue already has a parent'
            self.parents[sub] = int(m.group(1))
            return 0, '{}', ''
        if a[:2] == ['api', 'graphql']:
            return ok({'data': {'repository': {'issue': {'projectItems': {'nodes': []}}}}})
        if a[0] == 'api':
            path = a[1]
            if path.startswith(f'repos/{REPO}/milestones'):
                return ok([{'number': k, 'title': v[0]} for k, v in self.milestones.items() if v[1] == 'open'])
            if path.startswith(f'repos/{REPO}/issues?'):
                return ok([self._issue_json(n) for n in sorted(self.issues, reverse=True)][:50])
            m = re.fullmatch(rf'repos/{REPO}/issues/(\d+)', path)
            if m:
                return ok(self._issue_json(int(m.group(1))))
        raise AssertionError(f'unexpected gh call {a}')

    def field_issues(self):
        return {n: i for n, i in self.issues.items() if n >= 900}


DRAFT = '''## Problem

The owner, 2026-11-20 10:00 (hotkey): "{note}"

## Findings

- Run `surface:runs/{run}`, mark tick 1 (boot X), snap_ms 5, recorder c4a658.
- Flips (kernel ring, read before any probe): 800 samples reaching 66 s before the mark; intervals 10 s before: n 1200, median 8.33, p99 9.10, max 12.00 ms; 2 s after: n 240, median 8.33, p99 {p99}, max 40.00 ms.
  - commit: 12 flips, total n 12, median 1.00, p99 2.00, max 2.00 ms; part p99 (ms): -
- Field signature: `{sig}`; occurrences: 1; newest: `surface:runs/{run}`
'''


class Rig:
    def __init__(self, tmp, t=1_795_300_000.0):
        self.tmp = Path(tmp)
        self.runs = self.tmp / 'runs'
        self.field_dir = self.tmp / 'field'
        (self.field_dir / 'outbox').mkdir(parents=True)
        self.runs.mkdir()
        self.clock = Clock(t)
        self.gh = FakeGitHub(self.clock)
        self.p99 = {}

    def packet(self, run):
        inc = field.fr.incident(run)
        sig = inc['signature']
        (run / 'packet.json').write_text(json.dumps({'signature': sig}))
        (run / 'issue.md').write_text(DRAFT.format(note=inc.get('note', ''), run=run.name, sig=sig,
                                                   p99=self.p99.get(run.name, '20.00')))

    def mark(self, name, category='lag', note='stage manager switch stutters', age=700, trigger='owner', **extra):
        run = self.runs / name
        run.mkdir()
        inc = {'run': name, 't': self.clock.t - age, 'trigger': trigger, 'via': 'hotkey', 'category': category,
               'note': note, 'signature': f'owner:{category}' if trigger == 'owner' else f'late:{category}',
               'occurrences': 1, **extra}
        (run / 'incident.json').write_text(json.dumps(inc))
        (run / 'FINAL-handoff.json').write_text(json.dumps({'end_utc': 'x', 'cases': []}))
        (self.field_dir / 'outbox' / name).touch()
        return run

    def filer(self, ledger, after_step=None):
        gh = field.Gh(ledger, run=self.gh.run, sleep=self.clock.sleep, clock=self.clock.now)
        return field.Filer(gh, ledger, config=CONFIG, now=self.clock.now, packet=self.packet, after_step=after_step,
                           field_dir=self.field_dir, private_path=self.tmp / 'private-field.json')

    def sync(self, after_step=None, only=None):
        return field.sync(self.runs, self.field_dir, make_filer=lambda ledger: self.filer(ledger, after_step), only=only)

    def queued(self):
        return sorted(p.name for p in (self.field_dir / 'outbox').iterdir())


class FilingTests(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.mkdtemp()
        self.rig = Rig(self.tmp)

    def tearDown(self):
        shutil.rmtree(self.tmp)

    def assert_complete(self, gh, number, lane, area, priority, parent, milestone):
        self.assertEqual(gh.items[number], {'Lane': lane, 'Area': area, 'Priority': priority, 'Status': 'Todo'})
        self.assertEqual(gh.parents.get(number), parent)
        self.assertEqual(gh.issues[number]['milestone'], milestone)

    def test_killed_after_every_step_files_exactly_one_issue(self):
        k = 1
        while True:
            rig = Rig(Path(self.tmp) / f'k{k}')
            run = rig.mark('field-20261120-100000-aaaaaa', category='audio', note='crackle on the speakers')
            calls = []

            def hook(name):
                calls.append(name)
                if len(calls) == k:
                    raise Kill(name)
            try:
                rig.sync(after_step=hook)
                killed = False
            except Kill:
                killed = True
            self.assertEqual(rig.sync(), 0)
            issues = rig.gh.field_issues()
            self.assertEqual(len(issues), 1, f'killed after step {k}')
            n = next(iter(issues))
            self.assert_complete(rig.gh, n, 'I Audio', 'Media', 'P1 next', 615, 15)
            state = json.loads((run / 'state.json').read_text())
            self.assertEqual((state['done'], state['issue']), ('filed', n))
            self.assertEqual(rig.queued(), [])
            if not killed:
                break
            k += 1
        self.assertGreater(k, 8)   # packet, search, created, plan, item, four fields, parent, milestone, evidence

    def test_killed_between_create_and_state_is_found_by_its_title(self):
        rig = self.rig
        rig.mark('field-20261120-100000-bbbbbb')
        rig.gh.kill_after_create = True
        with self.assertRaises(Kill):
            rig.sync()
        rig.sync()
        self.assertEqual(len(rig.gh.field_issues()), 1)
        n = next(iter(rig.gh.field_issues()))
        self.assert_complete(rig.gh, n, 'D GPU', 'Graphics', 'P1 next', 48, None)

    def test_writes_are_paced_four_seconds_apart(self):
        rig = self.rig
        rig.mark('field-20261120-100000-cccccc')
        rig.sync()
        times = [t for t, _ in rig.gh.writes]
        self.assertGreater(len(times), 5)
        self.assertTrue(all(b - a >= field.WRITE_GAP_S for a, b in zip(times, times[1:])), times)

    def test_same_signature_edits_the_issue_and_keeps_foreign_text(self):
        rig = self.rig
        rig.mark('field-20261120-100000-dddddd')
        rig.sync()
        n = next(iter(rig.gh.field_issues()))
        foreign = '\n- Device agent: the stutter follows the Stage Manager strip (run Q2).\n'
        rig.gh.issues[n]['body'] += foreign
        rig.p99['field-20261120-110000-eeeeee'] = '48.50'
        rig.mark('field-20261120-110000-eeeeee')
        rig.sync()
        self.assertEqual(len(rig.gh.field_issues()), 1, 'no second issue')
        body = rig.gh.issues[n]['body']
        self.assertIn(foreign, body)
        self.assertIn('- Field signature: `owner:lag`; occurrences: 2; newest: `surface:runs/field-20261120-110000-eeeeee`',
                      body)
        self.assertIn('p99 48.50', body, 'the worse flip table replaces the old one')
        self.assertNotIn('p99 20.00', body)
        self.assertIn('Run `surface:runs/field-20261120-100000-dddddd`', body, 'the rest of the body stays')
        self.assertEqual(rig.queued(), [])

        # A third occurrence the same day waits; the next day one edit carries both.
        rig.p99['field-20261120-120000-ffffff'] = '30.00'
        rig.mark('field-20261120-120000-ffffff')
        edits = len(rig.gh.writes)
        rig.sync()
        self.assertEqual(len(rig.gh.writes), edits, 'at most one edit per signature per day')
        self.assertEqual(rig.queued(), ['field-20261120-120000-ffffff'])
        rig.clock.t += 86_400
        rig.sync()
        body = rig.gh.issues[n]['body']
        self.assertIn('occurrences: 3; newest: `surface:runs/field-20261120-120000-ffffff`', body)
        self.assertIn('p99 48.50', body, 'a better table does not replace a worse one')
        self.assertEqual(rig.queued(), [])

    def test_daily_cap_keeps_the_rest_queued(self):
        rig = self.rig
        for i in range(7):
            rig.mark(f'field-20261120-10000{i}-{i:06d}', trigger='late', category='lag', signature=f'late:R{i}',
                     note='')
        rig.sync()
        self.assertEqual(len(rig.gh.field_issues()), field.DAILY_NEW)
        self.assertEqual(len(rig.queued()), 2)
        for n in rig.gh.field_issues():
            self.assertEqual(rig.gh.items[n]['Priority'], 'P2 later')
        rig.clock.t += 86_400
        rig.sync()
        self.assertEqual(len(rig.gh.field_issues()), 7)
        self.assertEqual(rig.queued(), [])

    def test_rate_limit_waits_five_minutes_and_resumes(self):
        rig = self.rig
        rig.mark('field-20261120-100000-gggggg')
        rig.gh.rate_limit = 1
        rig.sync()
        self.assertIn(field.RATE_WAIT_S, rig.clock.slept)
        self.assertEqual(len(rig.gh.field_issues()), 1)
        self.assertEqual(rig.queued(), [])

    def test_offline_pass_leaves_the_queue(self):
        rig = self.rig
        a = rig.mark('field-20261120-100000-hhhhhh')
        rig.mark('field-20261120-100001-iiiiii', category='crash')
        rig.gh.offline = True
        self.assertEqual(rig.sync(), 0)
        self.assertEqual(rig.queued(), ['field-20261120-100000-hhhhhh', 'field-20261120-100001-iiiiii'])
        self.assertNotIn('issue', json.loads((a / 'state.json').read_text()))
        rig.gh.offline = False
        rig.sync()
        self.assertEqual(len(rig.gh.field_issues()), 2)
        self.assertEqual(rig.queued(), [])

    def test_owner_note_window_is_respected(self):
        rig = self.rig
        run = rig.mark('field-20261120-100000-jjjjjj', age=100)
        rig.sync()
        self.assertEqual(rig.gh.field_issues(), {})
        self.assertEqual(rig.queued(), ['field-20261120-100000-jjjjjj'])
        # The owner's note arrives inside the window and is in the filed issue.
        (run / 'note.json').write_text(json.dumps({'category': 'audio', 'note': 'speakers pop at login'}))
        rig.clock.t += 501
        rig.sync()
        issues = rig.gh.field_issues()
        self.assertEqual(len(issues), 1)
        i = next(iter(issues.values()))
        self.assertIn('speakers pop at login', i['body'])
        self.assertIn('`owner:audio`', i['body'])
        self.assertTrue(i['title'].startswith('Field audio: speakers pop at login'))

    def test_closed_milestone_is_never_set(self):
        rig = self.rig
        rig.mark('field-20261120-100000-kkkkkk', category='crash', note='Finder quit')
        rig.sync()
        n = next(iter(rig.gh.field_issues()))
        self.assert_complete(rig.gh, n, 'A Integration', 'Platform', 'P1 next', 34, None)
        self.assertFalse(any('--milestone' in a for _, a in rig.gh.writes))

    def test_unmapped_category_goes_to_backlog_without_parent(self):
        rig = self.rig
        rig.mark('field-20261120-100000-llllll', category='other', note='something odd')
        rig.sync()
        n = next(iter(rig.gh.field_issues()))
        self.assert_complete(rig.gh, n, 'Backlog', 'Platform', 'P1 next', None, None)

    def test_automatic_trigger_files_under_its_readout_issue(self):
        rig = self.rig
        run = rig.mark('field-20261120-100000-mmmmmm', trigger='late', category='display', note='',
                       signature='late:flip-gap', readout='flips')
        (run / 'FINAL-handoff.json').write_text(json.dumps({'end_utc': 'x', 'cases': [{'id': 'flips', 'issue': '#615'}]}))
        rig.sync()
        n = next(iter(rig.gh.field_issues()))
        self.assertEqual(rig.gh.parents[n], 615)
        self.assertEqual(rig.gh.items[n]['Priority'], 'P2 later')
        self.assertEqual(rig.gh.issues[n]['milestone'], 15)


class WorseFlips(unittest.TestCase):
    def test_only_a_worse_table_replaces(self):
        old = DRAFT.format(note='x', run='r1', sig='s', p99='20.00') + '- other line\n'
        new = DRAFT.format(note='x', run='r2', sig='s', p99='30.00')
        out = field.worse_flips(old, new)
        self.assertIn('p99 30.00', out)
        self.assertIn('- other line', out)
        self.assertIn('Run `surface:runs/r1`', out)
        self.assertEqual(field.worse_flips(out, old), out)


class BundleAndPullTests(unittest.TestCase):
    def setUp(self):
        self.tmp = Path(tempfile.mkdtemp())
        self.rig = Rig(self.tmp)

    def tearDown(self):
        shutil.rmtree(self.tmp)

    def _bsxf(self, n):
        head = struct.pack('<4s5IQ', b'BSXF', 1, 32, 32, n, 0, n + 10)
        return head + b''.join(struct.pack('<QII8H', (i + 1) * 8_333_333, i, 2000, *([250] * 8)) for i in range(n))

    def test_compact_bundle_determinism_and_2mb_cap(self):
        run = self.rig.mark('field-20261129-015000-3d404b', category='lag')
        (run / 'snap').mkdir()
        (run / 'post').mkdir()
        (run / 'pre').mkdir()
        (run / 'prev').mkdir()
        (run / 'packet.json').write_text(json.dumps({'v': 1, 'signature': 'owner:lag'}))
        # Incompressible pseudo-random text exceeding 2 MiB to exercise trimming/capping.
        noisy = bytearray()
        x = 0x9e3779b9
        for i in range(3 << 20):
            x = (x * 1664525 + 1013904223) & 0xffffffff
            noisy.append(33 + ((x >> 24) % 90))
            if i % 120 == 119:
                noisy[-1] = 10
        (run / 'snap/xe-log.txt').write_bytes(bytes(noisy))
        (run / 'post/ws.sample').write_bytes(bytes(noisy))
        (run / 'snap/flips.bin').write_bytes(self._bsxf(2000))
        (run / 'post/log.txt').write_text('log slice omitted in compact\n')
        (run / 'pre/window-1hz.jsonl').write_text('{"k":"s","t":100,"up":10,"gt":[500,0],"rc6":[400,1000]}\n')
        (run / 'prev/BOOT0000-1.seg').write_text('{"k":"c","t":95,"up":5,"d":{"flips0":60}}\n')

        out_a = self.tmp / 'a.tar.gz'
        out_b = self.tmp / 'b.tar.gz'
        field.pack_bundle(run, out_a, full=False)
        field.pack_bundle(run, out_b, full=False)
        self.assertEqual(out_a.read_bytes(), out_b.read_bytes())
        self.assertLessEqual(out_a.stat().st_size, field.COMPACT_BUNDLE_MAX_BYTES)
        with tarfile.open(out_a, 'r:gz') as tf:
            names = tf.getnames()
            self.assertIn('incident.json', names)
            self.assertIn('packet.json', names)
            self.assertIn('FINAL-handoff.json', names)
            self.assertIn('window/summary.json', names)
            self.assertNotIn('post/log.txt', names)
            self.assertNotIn('pre/window-1hz.jsonl', names)
            self.assertNotIn('prev/BOOT0000-1.seg', names)
            summary = json.loads(tf.extractfile('window/summary.json').read())
            self.assertEqual(summary['samples_1hz'], 1)
            self.assertEqual(summary['samples_5s'], 1)
            self.assertEqual(summary['prev_segments'], 1)
            self.assertEqual(summary['counters']['flips0'], 60)

    def test_full_bundle_on_field_request_set_bundle(self):
        run = self.rig.mark('field-20261129-020000-3d404b', category='lag')
        (run / 'snap').mkdir()
        (run / 'post').mkdir()
        (run / 'pre').mkdir()
        (run / 'post/log.txt').write_text('full log slice\n')
        (run / 'pre/window-1hz.jsonl').write_text('{"k":"s","t":200,"up":20,"gt":[600,0]}\n')
        (run / 'field-request.txt').write_text('field-request: set=bundle\n')
        self.assertTrue(field.wants_full_bundle(run))
        self.assertEqual(self.rig.sync(), 0)
        rel = self.rig.gh.releases[(REPO, 'field-2026-11')]
        asset = rel['assets']['field-20261129-020000-3d404b.tar.gz']
        self.assertLessEqual(len(asset), field.FULL_BUNDLE_MAX_BYTES)
        dl = self.tmp / 'full.tar.gz'
        dl.write_bytes(asset)
        with tarfile.open(dl, 'r:gz') as tf:
            names = tf.getnames()
            self.assertIn('post/log.txt', names)
            self.assertIn('pre/window-1hz.jsonl', names)
            self.assertIn('window/summary.json', names)

    def test_outbox_bundle_stays_queued_offline_and_drains_when_online(self):
        run = self.rig.mark('field-20261129-030000-3d404b', category='lag')
        (self.rig.field_dir / 'outbox' / run.name).unlink()
        outbox_tgz = self.rig.field_dir / 'outbox' / f'{run.name}.tar.gz'
        field.pack_bundle(run, outbox_tgz, full=False)
        self.rig.gh.offline_on_release = True
        self.assertEqual(self.rig.sync(), 0)
        self.assertEqual(self.rig.queued(), [f'{run.name}.tar.gz'])
        self.assertEqual(len(self.rig.gh.field_issues()), 1)

        # Back online: resumes at evidence step without creating a second issue, creates prerelease and drains outbox.
        self.rig.gh.offline_on_release = False
        self.assertEqual(self.rig.sync(), 0)
        self.assertEqual(len(self.rig.gh.field_issues()), 1)
        self.assertEqual(self.rig.queued(), [])
        rel = self.rig.gh.releases[(REPO, 'field-2026-11')]
        self.assertTrue(rel['prerelease'])
        self.assertIn(f'{run.name}.tar.gz', rel['assets'])

    def test_evidence_repo_override_and_offline_field_pull(self):
        priv = self.tmp / 'private-field.json'
        priv.write_text(json.dumps({'salt': 'test', 'evidence_repo': 'SForeKeeper/BigSurf-evidence'}))
        run = self.rig.mark('field-20261129-040000-3d404b', category='display')
        (run / 'snap').mkdir()
        (run / 'snap/flips.bin').write_bytes(self._bsxf(12))
        gh = field.Gh(field.Ledger(self.rig.field_dir), run=self.rig.gh.run, sleep=self.rig.clock.sleep,
                      clock=self.rig.clock.now)
        filer = field.Filer(gh, field.Ledger(self.rig.field_dir), config=CONFIG, now=self.rig.clock.now,
                            packet=self.rig.packet, field_dir=self.rig.field_dir, private_path=priv)
        self.assertEqual(filer.file(run), 'filed')
        self.assertIn(('SForeKeeper/BigSurf-evidence', 'field-2026-11'), self.rig.gh.releases)
        self.assertNotIn((REPO, 'field-2026-11'), self.rig.gh.releases)

        # Offline field pull extracts cleanly with zero SSH contact to the Surface.
        pulled = self.tmp / 'pulled' / run.name
        rc = field.pull_bundle(run.name, output=pulled, run_gh_fn=self.rig.gh.run, private_path=priv)
        self.assertEqual(rc, 0)
        self.assertEqual((pulled / 'snap/flips.bin').read_bytes(), self._bsxf(12))
        self.assertTrue((pulled / 'incident.json').is_file())
        self.assertTrue((pulled / 'packet.json').is_file())
        self.assertTrue((pulled / 'window/summary.json').is_file())

    def test_pull_rejects_tar_path_traversal(self):
        bad_tgz = self.tmp / 'bad.tar.gz'
        import gzip
        import io
        buf = io.BytesIO()
        with gzip.GzipFile(fileobj=buf, mode='wb', mtime=0) as gz:
            with tarfile.open(fileobj=gz, mode='w') as tf:
                ti = tarfile.TarInfo('../escape.txt')
                ti.size = 3
                tf.addfile(ti, io.BytesIO(b'bad'))
        bad_tgz.write_bytes(buf.getvalue())
        with self.assertRaises(ValueError):
            field.safe_extract_tar_gz(bad_tgz, self.tmp / 'dest')


if __name__ == '__main__':
    unittest.main()
