#!/usr/bin/env python3
"""#864 Repo R5b: tools/fetch-be201-wifi-deps.py --from-ref takes the pinned itlwm tree from the Git objects of a
refs.lock checkout (the Surface has no `gh`). A small Git repository stands in for refs/itlwm; the module's COMMIT
and TREE are pointed at it."""
import json
from pathlib import Path
import runpy
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
FILES = {'itl80211/openbsd/net80211/ieee80211.c': 'int a;\n', 'itl80211/linux/types.h': '#define T 1\n',
         'include/ClientKit/Api.h': 'struct api;\n', 'LICENSE': 'BSD\n',
         'itl80211/README.md': 'not selected\n', 'itlwm/itlwm.cpp': 'not selected\n', 'include/Other.h': 'no\n'}
SELECTED = {'itl80211/openbsd/net80211/ieee80211.c', 'itl80211/linux/types.h', 'include/ClientKit/Api.h', 'LICENSE'}


def git(repo, *args):
    return subprocess.run(['git', '-C', str(repo), *args], capture_output=True, text=True, check=True).stdout.strip()


class FromRef(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        base = Path(self.tmp.name)
        self.ref = base / 'itlwm'
        self.ref.mkdir()
        git(self.ref, 'init', '-q')
        for rel, text in FILES.items():
            (self.ref / rel).parent.mkdir(parents=True, exist_ok=True)
            (self.ref / rel).write_text(text)
        git(self.ref, 'add', '-A')
        git(self.ref, '-c', 'user.name=t', '-c', 'user.email=t@t', 'commit', '-q', '-m', 'pin')
        self.f = runpy.run_path(str(ROOT / 'tools/fetch-be201-wifi-deps.py'))
        self.commit, self.tree = git(self.ref, 'rev-parse', 'HEAD'), git(self.ref, 'rev-parse', 'HEAD^{tree}')
        self.out = base / 'deps'

    def tearDown(self):
        self.tmp.cleanup()

    def run_from_ref(self, commit=None, tree=None):
        g = self.f['from_ref'].__globals__
        g['COMMIT'], g['TREE'] = commit or self.commit, tree or self.tree
        return self.f['from_ref'](self.ref, self.out)

    def test_writes_exactly_the_selected_blobs_and_a_tree_the_build_verifies(self):
        self.run_from_ref()
        written = {str(p.relative_to(self.out)) for p in self.out.rglob('*') if p.is_file()}
        self.assertEqual(written, SELECTED | {'git-tree.json', 'provenance.json'})
        for rel in SELECTED:
            self.assertEqual((self.out / rel).read_text(), FILES[rel])
        tree = json.loads((self.out / 'git-tree.json').read_text())
        entries = self.f['verify_tree'](tree)   # what build-be201-wifi-runtime.py runs on the directory
        self.assertEqual({p for p, e in entries.items() if e['type'] == 'blob' and self.f['selected'](p)}, SELECTED)

    def test_a_commit_off_the_pinned_tree_is_refused(self):
        with self.assertRaisesRegex(SystemExit, 'does not reference the pinned Git tree'):
            self.run_from_ref(tree='0' * 40)
        self.assertFalse(self.out.exists())

    def test_an_existing_output_is_not_overwritten(self):
        self.out.mkdir()
        with self.assertRaisesRegex(SystemExit, 'Output exists'):
            self.run_from_ref()

    def test_a_tree_whose_listing_does_not_hash_to_the_pin_is_refused(self):
        g = self.f['from_ref'].__globals__
        real = g['git_objects']

        def listing_drops_a_file(ref, *args, data=None):
            out = real(ref, *args, data=data)
            if args[0] == 'ls-tree':
                out = b''.join(l + b'\n' for l in out.splitlines() if not l.endswith(b'\tLICENSE'))
            return out
        g['git_objects'] = listing_drops_a_file
        try:
            with self.assertRaisesRegex(ValueError, 'Merkle'):
                self.run_from_ref()
        finally:
            g['git_objects'] = real
        self.assertFalse(self.out.exists())


if __name__ == '__main__':
    unittest.main()
