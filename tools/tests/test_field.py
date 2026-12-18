"""Field mode (#871): tools/field_reduce.py and tools/field.py packet (#884) against fixture runs, the recorder's
install guard (tools/provision.py files_script with `replaces`, #881) and the uninstall that restores the stall
recorder, both run as shell against launchctl/install doubles. python3 -I tools/tests/test_field.py"""
import importlib.util
import json
import os
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / 'tools'))
import field_reduce as fr  # noqa: E402


def load(name, rel):
    spec = importlib.util.spec_from_file_location(name, ROOT / rel)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


field = load('bigsurf_field_tool', 'tools/field.py')
provision = load('bigsurf_provision_for_field', 'tools/provision.py')

LAUNCHCTL = r'''#!/bin/sh
# launchctl double: state in $LCSTATE/loaded/<label>, $LCSTATE/disabled/<label>; calls appended to $LCSTATE/log
echo "$*" >> "$LCSTATE/log"
cmd=$1; shift
case "$cmd" in
  print) l=${1##*/}; [ -f "$LCSTATE/loaded/$l" ] || exit 113
         case " $LC_NOT_RUNNING " in *" $l "*) echo "state = spawn scheduled";; *) echo "state = running";; esac;;
  bootout) l=${1##*/}; [ -f "$LCSTATE/loaded/$l" ] || exit 3; rm "$LCSTATE/loaded/$l";;
  bootstrap) l=$(basename "$2" .plist)
         case " $LC_FAIL_BOOTSTRAP " in *" $l "*) exit 5;; esac
         [ -f "$LCSTATE/disabled/$l" ] && exit 5
         touch "$LCSTATE/loaded/$l";;
  disable) touch "$LCSTATE/disabled/${1#system/}";;
  enable) rm -f "$LCSTATE/disabled/${1#system/}";;
esac
exit 0
'''
INSTALL = r'''#!/bin/sh
# install(1) double: ignores owner, group and mode
echo "install $*" >> "$LCSTATE/log"
dir=0
while [ $# -gt 2 ] || [ "$1" = "-d" ] || [ "$1" = "-o" ] || [ "$1" = "-g" ] || [ "$1" = "-m" ]; do
  case "$1" in -d) dir=1; shift;; -o|-g|-m) shift 2;; *) break;; esac
done
if [ $dir = 1 ]; then mkdir -p "$1"; else cp "$1" "$2"; fi
'''


class ShellDoubles:
    def __init__(self, tmp):
        self.tmp = Path(tmp)
        self.bin = self.tmp / 'bin'
        self.state = self.tmp / 'lc'
        for d in (self.bin, self.state / 'loaded', self.state / 'disabled'):
            d.mkdir(parents=True)
        (self.state / 'log').write_text('')
        for name, text in (('launchctl', LAUNCHCTL), ('install', INSTALL), ('sleep', '#!/bin/sh\nexit 0\n'),
                           ('stat', '#!/bin/sh\necho "${CONSOLE_UID:-501}"\n')):
            (self.bin / name).write_text(text)
            (self.bin / name).chmod(0o755)

    def run(self, lines, **env):
        e = dict(os.environ, PATH=f'{self.bin}:/usr/bin:/bin', LCSTATE=str(self.state), **env)
        return subprocess.run(['/bin/sh', '-c', '; '.join(lines)], env=e, capture_output=True, text=True).returncode

    def loaded(self, label):
        return (self.state / 'loaded' / label).exists()

    def disabled(self, label):
        return (self.state / 'disabled' / label).exists()

    def log(self):
        return (self.state / 'log').read_text().splitlines()


class FieldInstallGuard(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.mkdtemp()
        self.sh = ShellDoubles(self.tmp)
        self.stage = Path(self.tmp) / 'stage'
        self.stage.mkdir()
        dest = Path(self.tmp) / 'root'
        self.c = {'id': 'field', 'kind': 'files', 'launchd': 'org.bigsurf.field', 'replaces': 'org.bigsurf.stall',
                  'files': [{'dest': str(dest / 'usr/local/libexec/bigsurf-field'), 'mode': '755'},
                            {'dest': str(dest / 'Library/LaunchDaemons/org.bigsurf.field.plist'), 'mode': '644'}]}
        for i in range(2):
            (self.stage / str(i)).write_text(f'file {i}')
        (self.sh.state / 'loaded/org.bigsurf.stall').touch()

    def tearDown(self):
        shutil.rmtree(self.tmp)

    def test_new_daemon_in_place_before_the_old_one_goes(self):
        rc = self.sh.run(provision.files_script(self.c, str(self.stage)))
        self.assertEqual(rc, 0)
        self.assertTrue(self.sh.loaded('org.bigsurf.field'))
        self.assertFalse(self.sh.loaded('org.bigsurf.stall'))
        self.assertTrue(self.sh.disabled('org.bigsurf.stall'))   # does not come back at the next boot
        log = self.sh.log()
        last_copy = max(i for i, l in enumerate(log) if l.startswith('install -o'))
        stall_out = log.index('bootout system/org.bigsurf.stall')
        self.assertLess(last_copy, stall_out)
        self.assertTrue(all(Path(f['dest']).is_file() for f in self.c['files']))

    def old_agent(self):
        dest = Path(self.tmp) / 'root/Library/LaunchAgents/org.bigsurf.field-sync.plist'
        dest.parent.mkdir(parents=True, exist_ok=True)
        dest.write_text('old agent')
        (self.sh.state / 'loaded/org.bigsurf.field-sync').touch()   # an earlier install's filing agent runs
        return dest

    def test_install_removes_a_leftover_filing_agent(self):
        self.old_agent()
        self.c['retire_agent'] = 'org.bigsurf.field-sync'
        self.assertEqual(self.sh.run(provision.files_script(self.c, str(self.stage))), 0)
        self.assertFalse(self.sh.loaded('org.bigsurf.field-sync'))
        self.assertTrue(self.sh.loaded('org.bigsurf.field'))

    def test_uninstall_removes_the_filing_agent(self):
        dest = self.old_agent()
        prefix = Path(self.tmp) / 'root'
        self.assertEqual(self.sh.run(field.uninstall_script(str(prefix))), 0)
        self.assertFalse(self.sh.loaded('org.bigsurf.field-sync'))
        self.assertFalse(dest.exists())

    def test_failed_copy_leaves_the_stall_recorder_running(self):
        (self.stage / '1').unlink()
        self.assertNotEqual(self.sh.run(provision.files_script(self.c, str(self.stage))), 0)
        self.assertTrue(self.sh.loaded('org.bigsurf.stall'))
        self.assertNotIn('bootout system/org.bigsurf.stall', self.sh.log())

    def test_new_daemon_refused_brings_the_stall_recorder_back(self):
        rc = self.sh.run(provision.files_script(self.c, str(self.stage)), LC_FAIL_BOOTSTRAP='org.bigsurf.field')
        self.assertNotEqual(rc, 0)
        self.assertTrue(self.sh.loaded('org.bigsurf.stall'))
        self.assertFalse(self.sh.disabled('org.bigsurf.stall'))

    def test_new_daemon_not_running_brings_the_stall_recorder_back(self):
        rc = self.sh.run(provision.files_script(self.c, str(self.stage)), LC_NOT_RUNNING='org.bigsurf.field')
        self.assertNotEqual(rc, 0)
        self.assertFalse(self.sh.loaded('org.bigsurf.field'))
        self.assertTrue(self.sh.loaded('org.bigsurf.stall'))

    def test_plain_files_component_unchanged(self):
        c = dict(self.c, launchd='org.bigsurf.field')
        del c['replaces']
        self.assertEqual(self.sh.run(provision.files_script(c, str(self.stage))), 0)
        self.assertTrue(self.sh.loaded('org.bigsurf.stall'))   # nothing else is touched
        self.assertTrue(self.sh.loaded('org.bigsurf.field'))

    def test_uninstall_restores_the_stall_recorder(self):
        self.assertEqual(self.sh.run(provision.files_script(self.c, str(self.stage))), 0)
        prefix = Path(self.tmp) / 'root'
        (prefix / 'Library/LaunchDaemons/org.bigsurf.stall.plist').write_text('stall')
        (prefix / 'usr/local/bin').mkdir(parents=True)
        (prefix / 'usr/local/bin/bigsurf-field').write_text('x')
        self.assertEqual(self.sh.run(field.uninstall_script(str(prefix))), 0)
        self.assertFalse(self.sh.loaded('org.bigsurf.field'))
        self.assertTrue(self.sh.loaded('org.bigsurf.stall'))
        self.assertFalse(self.sh.disabled('org.bigsurf.stall'))
        self.assertFalse((prefix / 'Library/LaunchDaemons/org.bigsurf.field.plist').exists())
        self.assertFalse((prefix / 'usr/local/bin/bigsurf-field').exists())
        # a second uninstall finds nothing to stop and changes nothing
        self.assertEqual(self.sh.run(field.uninstall_script(str(prefix))), 0)
        self.assertTrue(self.sh.loaded('org.bigsurf.stall'))


class FieldManifest(unittest.TestCase):
    def setUp(self):
        self.root = Path(tempfile.mkdtemp())
        (self.root / 'config').mkdir()
        shutil.copy(ROOT / provision.TEMPLATE, self.root / provision.TEMPLATE)
        for b, names in (('build/field-1', ('bigsurf-field', 'org.bigsurf.field.plist')),
                         ('build/stall-1', ('bigsurf-stall', 'org.bigsurf.stall.plist'))):
            (self.root / b).mkdir(parents=True)
            for n in names:
                (self.root / b / n).write_text(n)

    def tearDown(self):
        shutil.rmtree(self.root)

    def test_field_build_replaces_the_stall_entry(self):
        m = provision.template_manifest(provision.TEMPLATE, 't', {'field': 'build/field-1'}, root=self.root)
        ids = [c['id'] for c in m['components']]
        self.assertIn('field', ids)
        self.assertNotIn('stall', ids)
        c = next(c for c in m['components'] if c['id'] == 'field')
        self.assertEqual(c['replaces'], 'org.bigsurf.stall')
        self.assertEqual(c['retire_agent'], 'org.bigsurf.field-sync')
        self.assertEqual(sorted({f['dest'] for f in c['files']}), sorted(d for _, d, _ in provision.FIELD_FILES))
        final = next(c for c in m['components'] if c['id'] == 'final')
        self.assertIn('org.bigsurf.field', final['running'])
        self.assertNotIn('org.bigsurf.stall', final['running'])

    def test_both_recorders_refused(self):
        with self.assertRaises(provision.ProvisionError):
            provision.template_manifest(provision.TEMPLATE, 't', {'field': 'build/field-1', 'stall': 'build/stall-1'},
                                        root=self.root)


def flip_dump(ticks):
    head = struct.pack('<4s5IQ', b'BSXF', 1, 32, 32, len(ticks), 0, len(ticks) + 100)
    return head + b''.join(struct.pack('<QII8H', t, i, 5000 + (40000 if i == 3 else 0), *([500] * 8))
                           for i, t in enumerate(ticks))


SAMPLE = '''Analysis of sampling WindowServer (pid 155) every 1 millisecond
Call graph:
    1000 Thread_1   DispatchQueue_1: com.apple.main-thread  (serial)
    + 1000 start  (in dyld) + 100  [0x1000]
    +   900 nvmtl_commit  (in BigSurfMTLDriver) + 44  [0x20044]
    +     900 nvmtl_wait  (in BigSurfMTLDriver) + 12  [0x2100c]

Binary Images:
       0x20000 -        0x30000 +BigSurfMTLDriver (1) <0A1B2C3D-0000-1111-2222-333344445555> /Library/GPUBundles/BigSurfMTLDriver.bundle/Contents/MacOS/BigSurfMTLDriver
        0x1000 -         0x2000  dyld (1) <99999999-0000-1111-2222-333344445555> /usr/lib/dyld
'''


class FieldPacket(unittest.TestCase):
    def setUp(self):
        self.tmp = Path(tempfile.mkdtemp())
        self.run_dir = self.tmp / ('field-20261120-101010-' + fr.sig6('owner:none'))
        for d in ('snap', 'post'):
            (self.run_dir / d).mkdir(parents=True)
        mark = 100 * 10**9
        ticks = [mark - 70 * 10**9 + i * 8_333_333 for i in range(5)] + [mark - 10**9 + i * 8_333_333 for i in range(200)]
        (self.run_dir / 'snap/flips.bin').write_bytes(flip_dump(ticks))
        inc = {'v': 1, 'run': self.run_dir.name, 't': 1795300332.0, 'tick': mark, 'boot': '8CD81ABF',
               'trigger': 'owner', 'via': 'cli', 'category': '', 'note': 'switch stutters in /Users/owner/Projects',
               'signature': 'owner:none', 'snap_ms': 212, 'probes': ['sample:WindowServer@+0s'],
               'occurrences': 1, 'timebase': {'numer': 1, 'denom': 1}}
        (self.run_dir / 'incident.json').write_text(json.dumps(inc))
        (self.run_dir / 'note.json').write_text(json.dumps({'category': 'lag', 'note': 'stage manager switch stutters'}))
        (self.run_dir / 'FINAL-handoff.json').write_text(json.dumps({'run': self.run_dir.name, 'end_utc': 'x', 'cases': [
            {'id': 'flips', 'status': 'ok', 'evidence': 'snap/flips.bin'},
            {'id': 'uart', 'status': 'unavailable:no-key', 'evidence': '-', 'issue': '#863'}]}))
        (self.run_dir / 'snap/xe-state.txt').write_text('open')
        (self.run_dir / 'snap/power-status.txt').write_text('state=on mode=performance capped=1 trips=4')
        (self.run_dir / 'snap/gpu-power.txt').write_text('level=2 min=350 max=2050 act=1950 c=c0')
        (self.run_dir / 'snap/wifi.json').write_text(json.dumps([{'class': 'BigSurfWiFi', 'name': 'w', 'properties': {
            'Stage': 'run', 'SSID': 'HomeNet', 'MACAddress': 'aa:bb:cc:dd:ee:ff', 'IOPlatformSerialNumber': 'C02XYZ'}}]))
        (self.run_dir / 'post/pmset-batt.txt').write_text("Now drawing from 'Battery Power'\n")
        (self.run_dir / 'post/ws.sample').write_text(SAMPLE)
        self.field_dir = self.tmp / 'fieldd'
        (self.field_dir / 'boots').mkdir(parents=True)
        everyday = (ROOT / 'config/everyday-args.txt').read_text().split()
        (self.field_dir / 'boots/8CD81ABF.json').write_text(json.dumps({
            'bootargs': ' '.join(everyday[1:] + ['bigsurf-extra=1']), 'kexts': ['  1 0 0x0 0x0 0x0 org.bigsurf.Xe (1) AAAA-1 <>'],
            'os_build': '25A1'}))

    def tearDown(self):
        shutil.rmtree(self.tmp)

    def test_packet_decisions(self):
        p = field.packet(self.run_dir, self.field_dir, atos=lambda b, l, a: [])
        self.assertEqual(p['signature'], 'owner:lag')           # the note's category replaces the mark's none
        self.assertEqual(p['run'][-6:], fr.sig6('owner:none'))  # the directory keeps the mark-time signature
        self.assertEqual(p['incident']['note'], 'stage manager switch stutters')
        flips = p['reduced']['flips']
        self.assertGreaterEqual(flips['span_before_mark_s'], 60)
        self.assertEqual(flips['interval_ms_before']['n'], 120)   # 121 flips in the second before the mark
        self.assertEqual([u['id'] for u in p['unread']], ['uart'])
        checks = {c['id']: c for c in p['checks']}
        self.assertEqual(checks['xe-state']['state'], 'normal')
        self.assertEqual(checks['thermal-cap']['state'], 'NOT NORMAL')
        self.assertEqual(checks['sched-guard']['state'], 'could not be read')
        self.assertEqual(checks['gt-freq']['value'], '1950')
        ba = p['identity']['boot_args']
        self.assertEqual(ba['added'], ['bigsurf-extra=1'])
        self.assertEqual(len(ba['missing']), 1)
        self.assertEqual(p['identity']['power_source'], 'Battery Power')
        self.assertEqual(p['identity']['thermal_cap'], 1)
        self.assertEqual(p['probes'], ['sample:WindowServer@+0s'])
        self.assertEqual(p['frames']['post/ws.sample']['no_matching_build'], ['BigSurfMTLDriver'])

    def test_pre_window_rows_cover_the_minutes_before_the_mark(self):
        t = 1795300332.0
        (self.run_dir / 'pre').mkdir()
        lines = []
        for i in range(-700, 6):
            if -305 < i < -300:   # a 5 s hole in the window
                continue
            gt = 300 if i < -30 else 1200
            lines.append(json.dumps({'k': 's', 't': t + i, 'up': 5000 + i, 'gt': [gt, 0], 'rc6': [600, 1000],
                                     'load': [100, 900], 'mhz': [1200, 3000], 'mp': 2 if i == -10 else 1}))
        lines.append(json.dumps({'k': 'c', 't': t - 1, 'd': {}}))
        lines.append('{"k":"s","t":')   # torn last line
        (self.run_dir / 'pre/window-1hz.jsonl').write_text('\n'.join(lines))
        pre = field.packet(self.run_dir, self.field_dir, atos=lambda b, l, a: [])['reduced']['pre']
        self.assertEqual(pre['span_s'], 600.0)
        self.assertEqual(pre['max_gap_s'], 5.0)
        self.assertEqual(len(pre['rows']), 20)            # 10 minutes in rows of 30 s; nothing after the mark
        first, last = pre['rows'][0], pre['rows'][-1]
        self.assertEqual((first['from_s'], first['to_s']), (-600, -570))
        self.assertEqual((first['gt_mhz'], first['rc6_pct'], first['load_pct'], first['mhz']), (300, 60, [10, 90], [1200, 3000]))
        self.assertEqual((last['gt_mhz'], last['gt_max'], last['mp']), (1200, 1200, 2))
        self.assertIsNone(fr.pre_window(self.tmp, {'t': t}))   # a run without a window

    def test_redaction_applied_to_the_written_packet(self):
        priv = self.tmp / 'private-field.json'
        old = field.PRIVATE
        field.PRIVATE = priv
        try:
            # the owner's words may name the machine's own address; the packet carries its token instead
            (self.run_dir / 'note.json').write_text(json.dumps({'category': 'lag', 'note': 'dock aa:bb:cc:dd:ee:ff '
                                                                'drops, see /Users/owner/notes'}))
            field.write_packet(self.run_dir, self.field_dir)
        finally:
            field.PRIVATE = old
        text = (self.run_dir / 'packet.json').read_text() + (self.run_dir / 'issue.md').read_text()
        for secret in ('/Users/owner', 'aa:bb:cc:dd:ee:ff', 'HomeNet', 'C02XYZ'):
            self.assertNotIn(secret, text)
        salt = json.loads(priv.read_text())['salt']
        self.assertIn(fr.token('aa:bb:cc:dd:ee:ff', salt, 'mac'), text)
        self.assertIn('HomeNet', (self.run_dir / 'snap/wifi.json').read_text())   # raw stays as read
        self.assertEqual(oct(priv.stat().st_mode & 0o777), '0o600')


class FieldReduce(unittest.TestCase):
    def test_sig6_matches_the_recorder(self):
        self.assertEqual(fr.sig6('owner:lag'), '3d404b')   # userspace/BigSurfField/tests/FieldTests.cpp

    def test_signature_stable_across_pids_boots_and_addresses(self):
        a = fr.signature('crash', 'Safari[4411]', 'nvmtl_commit + 44 0x7ff8123', 'boot=8CD81ABF seq=10234')
        b = fr.signature('crash', 'Safari[912]', 'nvmtl_commit + 96 0x7ff9abc', 'boot=11112222 seq=7')
        self.assertEqual(a, b)
        self.assertNotEqual(a, fr.signature('crash', 'Safari[4411]', 'nvmtl_wait + 44 0x7ff8123', 'boot=1'))
        self.assertEqual(fr.signature('owner', 'lag'), 'owner:lag')

    def test_occurrence_line_edit_keeps_foreign_text(self):
        body = ('## Problem\n\nSomething.\n\n## Findings\n\n- A fact someone wrote.\n'
                '- Field signature: `late:HIDReportCallLate`; occurrences: 2; newest: `surface:runs/field-a`\n'
                '- Field signature: `owner:lag`; occurrences: 1; newest: `surface:runs/field-b`\n- Another fact.\n')
        out = fr.edit_occurrence(body, 'owner:lag', 3, 'field-c')
        self.assertIn('- Field signature: `owner:lag`; occurrences: 3; newest: `surface:runs/field-c`', out)
        self.assertIn('occurrences: 2; newest: `surface:runs/field-a`', out)
        self.assertEqual(out.replace(fr.occurrence_line('owner:lag', 3, 'field-c'), ''),
                         body.replace(fr.occurrence_line('owner:lag', 1, 'field-b'), ''))
        # a body without the line gets it at the end of Findings, before a following section
        out = fr.edit_occurrence('## Problem\n\nx\n\n## Findings\n\n- f\n\n## Other\n\ny\n', 'owner:lag', 1, 'r')
        self.assertLess(out.index('Field signature'), out.index('## Other'))
        self.assertIn('- f\n', out)
        out = fr.edit_occurrence('## Problem\n\nx\n', 'owner:lag', 1, 'r')
        self.assertTrue(out.startswith('## Problem\n\nx\n\n## Findings'))

    def test_redaction_levels(self):
        obj = {'path': '/Users/owner/Library/x', 'shared': '/Users/Shared/bigsurf/runs/a', 'MLB': 'C0X',
               'list': ['mac 11:22:33:44:55:66 up'], 'BSSID': '11:22:33:44:55:66', 'function': 'f'}
        light = fr.redact(obj, 'salt')
        self.assertEqual(light['path'], '~/Library/x')
        self.assertEqual(light['shared'], obj['shared'])
        self.assertNotIn('MLB', light)
        tok = fr.token('11:22:33:44:55:66', 'salt', 'mac')
        self.assertEqual(light['list'], [f'mac {tok} up'])
        self.assertEqual(light['BSSID'], tok)                # the same address gives the same token everywhere
        self.assertEqual(fr.redact(obj, 'salt', 'off'), obj)
        self.assertEqual(fr.redact(obj, 'salt', 'strict')['function'], '<function>')
        self.assertEqual(obj['path'], '/Users/owner/Library/x')   # the input is not changed

    def test_frames_resolve_against_the_matching_build(self):
        products = {'0A1B2C3D-0000-1111-2222-333344445555': Path('/b/BigSurfMTLDriver')}
        calls = []

        def atos(binary, load, addrs):
            calls.append((binary, load, addrs))
            return [f'sym{i} (in BigSurfMTLDriver) (/Users/x/src/BigSurf/userspace/BigSurfMetal/plugin/NVMTLDevice.m:{100 + i})'
                    for i, _ in enumerate(addrs)]
        r = fr.resolve_frames(SAMPLE, products, atos=atos)
        self.assertEqual(calls, [(Path('/b/BigSurfMTLDriver'), '0x20000', ['0x20044', '0x2100c'])])
        self.assertEqual([f['source'] for f in r['frames']],
                         ['userspace/BigSurfMetal/plugin/NVMTLDevice.m:100', 'userspace/BigSurfMetal/plugin/NVMTLDevice.m:101'])
        self.assertEqual(r['no_matching_build'], [])
        self.assertEqual(fr.resolve_frames(SAMPLE, {}, atos=atos)['no_matching_build'], ['BigSurfMTLDriver'])

    def test_checks_report_normal_rows_too(self):
        with tempfile.TemporaryDirectory() as d:
            (Path(d) / 'snap').mkdir()
            (Path(d) / 'snap/a.txt').write_text('capped=0\n')
            rows = [{'id': 'a', 'what': 'a', 'file': 'snap/a.txt', 'regex': r'capped=(\d+)', 'normal': '0'},
                    {'id': 'b', 'what': 'b', 'file': 'snap/a.txt', 'regex': r'trips=(\d+)', 'normal': '0'},
                    {'id': 'c', 'what': 'c', 'file': 'snap/none.txt', 'regex': '(x)', 'normal': 'x'}]
            self.assertEqual([c['state'] for c in fr.evaluate_checks(d, rows)],
                             ['normal', 'not found', 'could not be read'])

    def test_config_categories_cover_the_recorder(self):
        cfg = json.loads((ROOT / 'config/field.json').read_text())
        self.assertEqual(set(cfg['categories']), set(field.CATEGORIES))
        self.assertEqual(set(field.ACCEPTANCE), set(field.CATEGORIES))


if __name__ == '__main__':
    unittest.main()
