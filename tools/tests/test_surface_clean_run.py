"""surface.py clean-run: a run folder loses everything but its *.md reports; nothing outside it is touched."""
import importlib.util
import pathlib
import tempfile
import unittest

ROOT = pathlib.Path(__file__).resolve().parents[2]
SPEC = importlib.util.spec_from_file_location('surface_tool', ROOT / 'tools/surface.py')
surface = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(surface)


class CleanRunTests(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.base = pathlib.Path(self.tmp.name)
        (self.base / 'surface-access.json').write_text('{}')
        self.run = self.base / 'run-1'
        (self.run / 'raw').mkdir(parents=True)
        (self.run / 'report.md').write_text('# result')
        (self.run / 'trace.ktrace').write_bytes(b'x' * 100)
        (self.run / 'raw' / 'log.txt').write_text('log')
        (self.run / 'link').symlink_to(self.base / 'surface-access.json')

    def tearDown(self):
        self.tmp.cleanup()

    def test_keeps_reports_and_removes_the_rest(self):
        files, size = surface.clean_run(self.run, base=self.base)
        self.assertEqual(sorted(p.name for p in self.run.rglob('*')), ['report.md'])
        self.assertEqual((files, size), (3, 103))
        self.assertTrue((self.base / 'surface-access.json').exists(), 'a symlink is removed, never its target')

    def test_refuses_private_itself_and_state_folders(self):
        (self.base / 'coord' / 'x').mkdir(parents=True)
        for folder in (self.base, self.base / 'coord' / 'x', self.base.parent):
            with self.assertRaises(SystemExit):
                surface.clean_run(folder, base=self.base)
        self.assertTrue((self.base / 'surface-access.json').exists())


if __name__ == '__main__':
    unittest.main()
