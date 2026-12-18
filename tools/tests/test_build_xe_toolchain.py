#!/usr/bin/env python3
"""R5a (#826): tools/build-xe.py under any Apple clang the xe profile accepts.

A compiler major with a recorded vendored-warning table keeps the exact count comparison and the glue's -Werror; one
without a table builds, reports, and can record its table (--record-warning-counts); a compiler below the floor is
refused by tools/toolchain.py. Units are doubles carrying the diagnostics a compile would parse; the verdict logic,
the glue flags, the S4 failure summary and the recorder are build-xe.py's own."""
import hashlib
import importlib.util
import json
from pathlib import Path
import shutil
import tempfile
import types
import unittest

ROOT = Path(__file__).resolve().parents[2]
spec = importlib.util.spec_from_file_location('build_xe', ROOT / 'tools/build-xe.py')
X = importlib.util.module_from_spec(spec)
spec.loader.exec_module(X)
spec = importlib.util.spec_from_file_location('toolchain', ROOT / 'tools/toolchain.py')
T = importlib.util.module_from_spec(spec)
spec.loader.exec_module(T)

VENDORED = {'name': 'drm', 'lang': 'c', 'origin': 'vendored'}
DISPLAY = {'name': 'i915-display', 'lang': 'c', 'origin': 'vendored'}
GLUE = {'name': 'glue-cxx', 'lang': 'cxx', 'origin': 'glue'}
CONFIG = {
    'warning_policy': {'glue': 'test'}, 'suppressions': [], 'landing_dirs': {},
    'glue_warnings': ['-Wall', '-Werror'], 'glue_cxx_warnings': ['-Wall', '-Wextra', '-Werror'],
    'vendored_warning_tables': {'21': {'clang': 'Apple clang version 21.0.0 (clang-2100.4.1.1)'}},
    'vendored_warning_notes': [
        {'unit': 'vendor/drm/a.c', 'flag': '-Wunused-variable', 'counts': {'21': 2}, 'reason': 'kept'},
        {'unit': 'vendor/drm/b*.c', 'flag': '-Wformat', 'counts': {'21': 1}, 'reason': 'kept'}],
    'stage_profiles': {'disp': {'groups': [DISPLAY],
                                'vendored_warning_notes': [{'unit': 'vendor/i915/d.c', 'flag': '-Wcomment',
                                                            'counts': {'21': 1}, 'reason': 'kept'}]}},
}


def unit(group, rel, *warnings):
    u = X.Unit(group, rel)
    u.returncode = 0
    u.diagnostics = [{'file': 'src/' + rel, 'line': 1, 'kind': 'warning', 'flag': f, 'msg': 'm'} for f in warnings]
    u.stderr_empty = not warnings
    return u


def build(major, units, config=CONFIG):
    b = X.Build.__new__(X.Build)
    b.config = json.loads(json.dumps(config))
    b.stage_profile, b.profile = 'disp', b.config['stage_profiles']['disp']
    b.verdicts, b.units, b.profile_excluded = [], units, {}
    b.clang_major = major
    b.warning_table = b.config['vendored_warning_tables'].get(str(major))
    b.log = lambda message: b.lines.append(message)
    b.lines = []
    b.warn_verdicts()
    return b, {v['check']: v for v in b.verdicts}


def clang21_units(extra=()):
    return [unit(VENDORED, 'vendor/drm/a.c', '-Wunused-variable', '-Wunused-variable'),
            unit(VENDORED, 'vendor/drm/b1.c', '-Wformat'), unit(DISPLAY, 'vendor/i915/d.c', '-Wcomment'),
            unit(GLUE, 'glue/xnu/g.cpp'), *extra]


class WarningReference(unittest.TestCase):
    def test_a_major_with_a_table_compares_exactly_and_keeps_werror(self):
        b, v = build(21, clang21_units())
        self.assertTrue(v['T-WARN']['pass'] and v['T-WARN-VENDORED']['pass'])
        self.assertNotIn('report_only', v['T-WARN-VENDORED'])
        self.assertIn('-Werror', b.glue_flags(CONFIG['glue_cxx_warnings']))
        _, v = build(21, clang21_units()[1:] + [unit(VENDORED, 'vendor/drm/a.c', '-Wunused-variable')])
        self.assertFalse(v['T-WARN-VENDORED']['pass'])
        self.assertEqual(v['T-WARN-VENDORED']['details']['count_mismatch'][0]['observed'], 1)
        _, v = build(21, clang21_units([unit(VENDORED, 'vendor/drm/c.c', '-Wshadow')]))
        self.assertEqual(v['T-WARN-VENDORED']['details']['uncovered'], {'vendor/drm/c.c -Wshadow': 1})
        self.assertFalse(v['T-WARN-VENDORED']['pass'])
        _, v = build(21, clang21_units([unit(GLUE, 'glue/xnu/h.cpp', '-Wunused-variable')]))
        self.assertFalse(v['T-WARN']['pass'])

    def test_a_major_without_a_table_builds_reports_and_drops_werror(self):
        dirty = unit(GLUE, 'glue/xnu/h.cpp', '-Wunused-but-set-variable')
        b, v = build(17, [unit(VENDORED, 'vendor/drm/a.c', '-Wunused-variable'), dirty])
        self.assertNotIn('-Werror', b.glue_flags(CONFIG['glue_cxx_warnings']))
        self.assertTrue(v['T-WARN']['pass'] and v['T-WARN-VENDORED']['pass'])
        self.assertTrue(v['T-WARN-VENDORED']['report_only'])
        self.assertIsNone(v['T-WARN-VENDORED']['details']['reference'])
        self.assertEqual(b.warning_reference['glue_units_with_diagnostics'], ['glue/xnu/h.cpp'])
        self.assertEqual(b.warning_reference['by_file'], {'vendor/drm/a.c': {'-Wunused-variable': 1}})
        said = '\n'.join(b.lines)
        self.assertIn('no reference for Apple clang 17', said)
        self.assertIn('--record-warning-counts', said)
        self.assertIn('glue/xnu/h.cpp', said)

    def test_a_compiler_below_the_floor_or_not_apple_is_refused(self):
        xe = json.loads((ROOT / 'config/toolchain.json').read_text())['xe']
        with tempfile.TemporaryDirectory() as sdk:
            for clang, sdk_version, ok in (('Apple clang version 17.0.0 (clang-1700.3.19.1)', '26.0', True),
                                           ('Apple clang version 21.0.0 (clang-2100.3.34.2)', '27.0', True),
                                           ('Apple clang version 22.0.0 (clang-2200.0.1)', '27.0', True),
                                           ('Apple clang version 16.0.0 (clang-1600.0.26.6)', '26.0', False),
                                           ('Apple clang version 17.0.0 (clang-1700.3.19.1)', '15.5', False),
                                           ('Homebrew clang version 20.1.8', '26.0', False)):
                with self.subTest(clang=clang, sdk=sdk_version):
                    reason = T.check({'clang': clang, 'sdk_version': sdk_version, 'sdk_path': sdk}, xe)
                    self.assertEqual(reason is None, ok, reason)
        self.assertEqual(T.clang_major('Apple clang version 17.0.0 (clang-1700.3.19.1)'), 17)
        self.assertIsNone(T.clang_major('Homebrew clang version 20.1.8'))

    def test_a_rejected_flag_is_named_once_with_its_first_unit(self):
        units = []
        for i in range(30):
            u = unit(VENDORED, f'vendor/drm/u{i}.c')
            u.returncode, u.first_error = 1, "clang: error: unknown argument: '-fnew-flag'"
            units.append(u)
        units[-1].first_error = "src/vendor/drm/u29.c:4:2: error: call to undeclared function 'qsort'"
        lines = X.compile_error_summary(units)
        self.assertEqual(lines[0], 'S4: 30 units failed; 2 distinct first errors:')
        self.assertIn("29 units: clang: error: unknown argument: '-fnew-flag'  (first: vendor/drm/u0.c", lines[1])
        self.assertIn("1 units: error: call to undeclared function 'qsort'  (first: vendor/drm/u29.c", lines[2])


class Record(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.root = Path(self.tmp.name)
        self.config = self.root / 'kexts/BigSurfXe/build-config.json'
        self.config.parent.mkdir(parents=True)
        self.config.write_text(json.dumps(CONFIG, indent=2) + '\n')
        (self.root / 'vendor.c').write_text('int x;\n')

    def tearDown(self):
        self.tmp.cleanup()

    def finished(self, units, major=17, passed=True):
        b, _ = build(major, units)
        files = {}
        for rel in ('kexts/BigSurfXe/build-config.json', 'vendor.c'):
            files[rel] = hashlib.sha256((self.root / rel).read_bytes()).hexdigest()
        out = self.root / 'build/xe-1'
        out.mkdir(parents=True, exist_ok=True)
        (out / 'build.json').write_text(json.dumps({
            'pass': passed, 'stage_profile': 'disp', 'input_files': files, 'warning_reference': b.warning_reference,
            'profile_excluded': {}, 'units': [{'source': u.rel, 'group': u.group['name']} for u in units],
            'toolchain': {'clang': f'Apple clang version {major}.0.0 (clang-{major}00.3.19.1)',
                          'xcode': 'Command Line Tools 26.4', 'sdk_version': '26.4'}}))
        return out

    def record(self, out):
        return X.record_warning_counts(out, config_path=self.config, root=self.root)

    def test_record_writes_the_majors_table_and_then_compares_exactly(self):
        units = [unit(VENDORED, 'vendor/drm/a.c', '-Wunused-variable'), unit(VENDORED, 'vendor/drm/b1.c'),
                 unit(DISPLAY, 'vendor/i915/d.c', '-Wcomment', '-Wcomment'),
                 unit(DISPLAY, 'vendor/i915/e.c', '-Wshadow'), unit(VENDORED, 'vendor/drm/f.c', '-Wparentheses'),
                 unit(GLUE, 'glue/xnu/g.cpp')]
        said = self.record(self.finished(units))
        self.assertIn('Apple clang 17 table', said)
        config = json.loads(self.config.read_text())
        self.assertEqual(config['vendored_warning_tables']['17']['build'], 'xe-1')
        base = {n['unit']: n['counts'] for n in config['vendored_warning_notes']}
        disp = {n['unit']: n for n in config['stage_profiles']['disp']['vendored_warning_notes']}
        self.assertEqual(base['vendor/drm/a.c'], {'21': 2, '17': 1})
        self.assertEqual(base['vendor/drm/b*.c'], {'21': 1, '17': 0})
        self.assertEqual(base['vendor/drm/f.c'], {'17': 1})
        self.assertEqual(disp['vendor/i915/d.c']['counts'], {'21': 1, '17': 2})
        self.assertTrue(disp['vendor/i915/e.c']['reason'].startswith('unreviewed: '))
        _, v = build(17, units, config)
        self.assertTrue(v['T-WARN-VENDORED']['pass'])
        self.assertNotIn('report_only', v['T-WARN-VENDORED'])
        _, v = build(17, units[1:] + [unit(VENDORED, 'vendor/drm/a.c')], config)
        self.assertFalse(v['T-WARN-VENDORED']['pass'])
        _, v = build(21, clang21_units(), config)
        self.assertTrue(v['T-WARN-VENDORED']['pass'])

    def test_record_is_refused_when_it_would_be_wrong(self):
        plain = [unit(VENDORED, 'vendor/drm/a.c', '-Wunused-variable')]
        with self.assertRaisesRegex(X.RecordRefused, 'did not pass'):
            self.record(self.finished(plain, passed=False))
        with self.assertRaisesRegex(X.RecordRefused, 'already has a table'):
            self.record(self.finished(clang21_units(), major=21))
        with self.assertRaisesRegex(X.RecordRefused, 'glue units had diagnostics'):
            self.record(self.finished(plain + [unit(GLUE, 'glue/xnu/h.cpp', '-Wunused-variable')]))
        out = self.finished(plain)
        (self.root / 'vendor.c').write_text('int y;\n')
        with self.assertRaisesRegex(X.RecordRefused, 'input files differ'):
            self.record(out)
        self.assertEqual(json.loads(self.config.read_text()), CONFIG)

    def test_the_tracked_config_is_keyed_by_major(self):
        config = json.loads((ROOT / 'kexts/BigSurfXe/build-config.json').read_text())
        notes = config['vendored_warning_notes'] + [n for p in config['stage_profiles'].values()
                                                     for n in p.get('vendored_warning_notes', [])]
        self.assertIn('21', config['vendored_warning_tables'])
        for note in notes:
            self.assertNotIn('count', note)
            self.assertTrue(set(note['counts']) <= set(config['vendored_warning_tables']), note)


if __name__ == '__main__':
    unittest.main()
