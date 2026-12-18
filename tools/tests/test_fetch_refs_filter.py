#!/usr/bin/env python3
"""Repo R2 (#828): tools/fetch-refs.sh takes a list in BIGSURF_REF_FILTER.

The script runs from a temporary root with its own refs.lock; every reference is already checked out at its
pinned commit in the destination, so the run reaches only the "already at" branch and nothing is fetched."""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]


class Filter(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.root = Path(self.tmp.name)
        (self.root / 'tools').mkdir()
        shutil.copy2(ROOT / 'tools/fetch-refs.sh', self.root / 'tools/fetch-refs.sh')
        lines = []
        for name in ('alpha', 'beta', 'gamma'):
            repo = self.root / 'refs' / name
            repo.mkdir(parents=True)
            git = ['git', '-C', str(repo), '-c', 'user.name=t', '-c', 'user.email=t@t']
            subprocess.run(git + ['init', '-q'], check=True)
            subprocess.run(git + ['commit', '-q', '--allow-empty', '-m', name], check=True)
            commit = subprocess.run(git + ['rev-parse', 'HEAD'], capture_output=True, text=True).stdout.strip()
            lines.append(f'{name}\thttps://example.invalid/{name}.git\tv1\t{commit}\t-\n')
        (self.root / 'refs.lock').write_text('# test\n' + ''.join(lines))

    def tearDown(self):
        self.tmp.cleanup()

    def names(self, value):
        env = dict(os.environ)
        env.pop('BIGSURF_REF_FILTER', None)
        if value is not None:
            env['BIGSURF_REF_FILTER'] = value
        out = subprocess.run(['sh', str(self.root / 'tools/fetch-refs.sh')], capture_output=True, text=True, env=env)
        self.assertEqual(out.returncode, 0, out.stderr)
        return [line.split()[1] for line in out.stdout.splitlines() if line.startswith('= ')]

    def test_a_list_selects_exactly_its_names(self):
        self.assertEqual(self.names('alpha,gamma'), ['alpha', 'gamma'])
        self.assertEqual(self.names('gamma beta'), ['beta', 'gamma'])
        self.assertEqual(self.names('beta'), ['beta'])
        self.assertEqual(self.names('alp'), [])
        self.assertEqual(self.names(None), ['alpha', 'beta', 'gamma'])


if __name__ == '__main__':
    unittest.main()
