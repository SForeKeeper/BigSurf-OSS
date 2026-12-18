#!/usr/bin/env python3
"""Repo R2 (#828): the kext toolchain profile (tools/toolchain.py, config/toolchain.json) that replaced the
"Xcode 27.2" name check in build-watchdog, build-btskip, build-sched and build-power.

xcode-select and xcrun are doubles answering as full Xcode or as the Command Line Tools; the four build scripts
run with --help only, to show they no longer require --developer-dir."""
import argparse
import importlib.util
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
spec = importlib.util.spec_from_file_location('toolchain', ROOT / 'tools/toolchain.py')
T = importlib.util.module_from_spec(spec)
spec.loader.exec_module(T)
PROFILE = json.loads((ROOT / 'config/toolchain.json').read_text())['kext']


class Refused(Exception):
    pass


class Parser(argparse.ArgumentParser):
    def error(self, message):
        raise Refused(message)


def answers(clang, sdk_version, sdk_path, selected='/Library/Developer/CommandLineTools'):
    def run(argv, **kwargs):
        if argv[0] == '/usr/bin/xcode-select':
            return selected + '\n'
        flag = argv[1] if argv[1] == 'clang' else argv[3]
        return {'clang': clang + '\nTarget: x86_64-apple-darwin25.7.0\n', '--show-sdk-path': sdk_path,
                '--show-sdk-version': sdk_version, '--show-sdk-build-version': '25E241'}[flag] + '\n'
    return run


class Toolchain(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.sdk = self.tmp.name

    def tearDown(self):
        self.tmp.cleanup()

    def test_the_command_line_tools_are_accepted_and_their_facts_recorded(self):
        run = answers('Apple clang version 17.0.0 (clang-1700.0.13.5)', '26.4', self.sdk)
        env, sdkroot, found = T.require(Parser(), None, run=run)
        self.assertEqual((env['DEVELOPER_DIR'], sdkroot, found['kind']),
                         ('/Library/Developer/CommandLineTools', self.sdk, 'command-line-tools'))
        T.record(self.tmp.name, found)
        self.assertEqual(json.loads((Path(self.tmp.name) / 'toolchain.json').read_text())['sdk_version'], '26.4')

    def test_full_xcode_is_accepted(self):
        xcode = Path(self.tmp.name, 'Xcode.app/Contents/Developer')
        (xcode / 'usr/bin').mkdir(parents=True)
        (xcode / 'usr/bin/xcodebuild').write_text('')
        run = answers('Apple clang version 21.0.0 (clang-2100.4.1.1)', '27.2', self.sdk)
        _, _, found = T.require(Parser(), str(xcode), run=run)
        self.assertEqual((found['kind'], found['developer_dir']), ('xcode', str(xcode.resolve())))

    def test_old_or_foreign_compilers_and_sdks_are_refused(self):
        for clang, sdk, why in (('Apple clang version 16.0.0 (clang-1600.0.26.6)', '26.0', 'older than'),
                                ('clang version 21.1.0 (Homebrew)', '27.0', 'not Apple clang'),
                                ('Apple clang version 21.0.0 (clang-2100.3.34.2)', '15.5', 'SDK')):
            with self.subTest(clang=clang), self.assertRaisesRegex(Refused, why):
                T.require(Parser(), None, run=answers(clang, sdk, self.sdk))
        with self.assertRaisesRegex(Refused, 'not a directory'):
            T.require(Parser(), None, run=answers('Apple clang version 17.0.0', '26.4', self.sdk + '/missing'))

    def test_the_build_scripts_no_longer_require_a_developer_dir(self):
        for name in ('build-watchdog', 'build-btskip', 'build-sched', 'build-power', 'build-display', 'test-display',
                     'build-accel', 'build-xe'):   # #831: the display, accelerator and xe builds too
            out = subprocess.run([sys.executable, '-I', ROOT / f'tools/{name}.py', '--help'],
                                 capture_output=True, text=True)
            self.assertEqual(out.returncode, 0, out.stderr)
            self.assertIn('[--developer-dir DEVELOPER_DIR]', ' '.join(out.stdout.split()))

    def test_developer_dir_follows_the_callers_developer_dir_before_xcode_select(self):
        """#831: test-display.py runs build-display.py and preflight-display.py under the toolchain it chose."""
        def selected(argv, **kwargs):
            return '/Library/Developer/CommandLineTools\n'
        self.assertEqual(T.developer_dir(None, selected, environ={'DEVELOPER_DIR': self.sdk}),
                         str(Path(self.sdk).resolve()))
        self.assertEqual(T.developer_dir(None, selected, environ={}), '/Library/Developer/CommandLineTools')
        self.assertEqual(T.developer_dir('/given', selected, environ={'DEVELOPER_DIR': self.sdk}), '/given')


if __name__ == '__main__':
    unittest.main()
