#!/usr/bin/env python3
"""Execute the production shell/Perl operator against isolated live process doubles.

The fixture owns/reaps every fake bridge. No system launchd job is contacted.
"""
import contextlib
import json
import os
from pathlib import Path
import signal
import subprocess
import sys
import tempfile
import threading
import time
import unittest

ROOT = Path(__file__).resolve().parents[2]
ENTRY = ROOT / 'tools/bluetooth-retention-run.sh'
HISTORY_SIZE = 34_246_817

COMMON = r'''
import contextlib, fcntl, json, os, pathlib, signal, sys, time
R = pathlib.Path(os.environ['BS708_ROOT'])
C = json.loads((R/'config.json').read_text())
@contextlib.contextmanager
def state():
    with (R/'state.lock').open('a') as lock:
        fcntl.flock(lock, fcntl.LOCK_EX)
        d = json.loads((R/'state.json').read_text())
        yield d
        p = R/('state.'+str(os.getpid())+'.tmp')
        p.write_text(json.dumps(d)); p.replace(R/'state.json')
def emit(text):
    with (R/'bluetooth.log').open('a') as f: f.write(text+'\n'); f.flush()
'''

BRIDGE = COMMON + r'''
i = int(sys.argv[1])
def term(sig, frame):
    if i == 0 and C.get('term_timeout'): return
    emit('stop: signal')
    raise SystemExit(0)
signal.signal(signal.SIGTERM, term)
if i:
    if C.get('flood_case') == i:
        emit('x'*262145)
    if C.get('total_flood_case') == i:
        with (R/'bluetooth.log').open('r+b') as f:
            f.truncate(f.seek(0,2)+17*1024*1024)
    if C.get('truncate_case') == i:
        (R/'bluetooth.log').write_text('')
    if C.get('no_bind_case') != i:
        with state() as d: g=d['generation']
        # Split writes exercise the actual production parser's pending-line path.
        with (R/'bluetooth.log').open('a') as f:
            f.write('bound genera'); f.flush()
            time.sleep(.015)
            f.write('tion='+str(g)+'\n'); f.flush()
        emit('controller ready uuid=fixture elapsed=20 ms')
        if C.get('reset_case') == i:
            if not C.get('no_hci'):   # a job without --verbose logs no per-command HCI
                emit('HCI host-command command opcode=0x0c03')
            emit('own Reset submitted token=1 generation='+str(g))
            emit('own Reset recovering generation='+str(g))
            if not C.get('no_hci'):
                emit('HCI receive CommandComplete ncmd=3 opcode=0x0c03 status=0x00')
            with state() as d: d['generation'] += 1; g=d['generation']
            emit('own Reset complete generation='+str(g))
        if C.get('unaccounted_generation_case') == i:
            with state() as d: d['generation'] += 1
        if C.get('attempt_change_case') == i:
            with state() as d: d['attempts'] += 1
        if C.get('uuid_change_case') == i:
            with state() as d: d['uuid']='AAAAAAAA-BBBB-CCCC-DDDD-EEEEEEEEEEEE'
        if C.get('service_change_case') == i:
            with state() as d: d['entry'] += 1
        emit('HCI submit command opcode=0x1001')
        emit('submit token=2 generation='+str(g)+' result=0x00000000 commandDepth=1 aclDepth=0')
        emit('record kind=2 type=1 generation='+str(g)+' token=2 length=0 status=0x00000000 eventDepth=0')
        if C.get('missing_hci_case') != i:
            status = '0x01' if C.get('bad_hci_case') == i else '0x00'
            emit('HCI receive CommandComplete ncmd=3 opcode=0x1001 status='+status)
        emit('HCI service CommandComplete ncmd=3 opcode=0x1001 status=0x00')
while True: time.sleep(.01)
'''

DOUBLE = COMMON + r'''
name = pathlib.Path(sys.argv[0]).name
label = os.environ.get('BIGSURF_708_COMMAND_LABEL','')
if label == C.get('hang_label'): time.sleep(3.3)
with state() as d:
    v=dict(d)
    if name == 'launchctl':
        d['commands'].append(sys.argv[1:])
        if sys.argv[1] == 'kickstart': d['kicks'] += 1
if name == 'launchctl':
    if sys.argv[1] == 'kickstart':
        if C.get('already_running') and v.get('pid'):
            print('service is running',file=sys.stderr); sys.exit(1)
        sys.exit(0)
    pid=C.get('override_pid',v.get('pid',0))
    if pid: print('pid =',pid)
    if v.get('last_signal'): print('last terminating signal = Killed: 9')
    else: print('last exit code = 0')
elif name == 'ps':
    if 'comm=' in sys.argv: print(str(R/('wrong-bridge' if C.get('wrong_path_case') == v.get('instance') else 'bridge.py')))
    else: print(str(R/'bridge.py')+' --service' + (' --verbose' if C.get('verbose') else ''))
elif name == 'kextstat': print('org.bigsurf.BigSurfBluetooth '+v['uuid'])
elif name == 'btctl':
    st='Recovering' if C.get('recovering') else 'Online'
    print('client.state='+st+' client.generation='+str(v['generation'])+' client.writableSlots=1 client.commandCredits=3 client.nativeAdapterBound=0 client.lastError=0x00000000')
elif name == 'ioreg':
    fields={'IORegistryEntryID':v['entry'],'FirmwareStartAttempts':v['attempts'],
        'FirmwareRunning':True,'OperationalBootComplete':True,'FirmwarePowerState':'D0',
        'RuntimeState':5 if C.get('recovering') else 2,'RuntimeLastError':0,
        'TransportFault':False,'Generation':v['generation']}
    print('<plist><array>')
    if C.get('multi_node'):
        # The subtree around the service: a parent node has IORegistryEntryID too, and no FirmwareRunning.
        print('<dict><key>IORegistryEntryID</key><integer>900001</integer><key>IOClass</key><string>IOPlatformDevice</string></dict>')
    print('<dict>')
    for k,x in fields.items():
        print('<key>'+k+'</key>')
        if isinstance(x,bool): print('<'+str(x).lower()+'/>')
        elif isinstance(x,int): print('<integer>'+str(x)+'</integer>')
        else: print('<string>'+x+'</string>')
    print('</dict></array></plist>')
'''


class Fixture:
    def __init__(self, config):
        self.temp = tempfile.TemporaryDirectory(prefix='bs708-')
        self.root = Path(self.temp.name)
        self.config = config
        self.env = {**os.environ, 'BS708_ROOT': str(self.root)}
        self.lock = threading.Lock()
        self.stop = threading.Event()
        self.processes = []
        (self.root / 'host-double-root').write_text('BigSurf708 isolated host doubles\n')
        (self.root / 'config.json').write_text(json.dumps(config))
        (self.root / 'state.lock').touch()
        (self.root / 'state.json').write_text(json.dumps(dict(
            pid=0, generation=7, entry=42, attempts=1,
            uuid='12345678-1234-1234-1234-123456789ABC',
            kicks=0, commands=[], last_signal=0)))
        # Real 34,246,817-byte historical file, including an old unmatched Reset.
        with (self.root / 'bluetooth.log').open('wb') as f:
            block = b'historical prior daemon line\n' * 2048
            left = HISTORY_SIZE
            while left:
                part = block[:left]
                f.write(part)
                left -= len(part)
            f.seek(0)
            f.write(b'own Reset submitted token=999 generation=1\n')
        (self.root / 'bridge.py').write_text('#!' + sys.executable + '\n' + BRIDGE)
        (self.root / 'bridge.py').chmod(0o700)
        (self.root / 'bin').mkdir()
        for name in ('ps', 'launchctl', 'ioreg', 'kextstat', 'btctl'):
            p = self.root / 'bin' / name
            p.write_text('#!' + sys.executable + '\n' + DOUBLE)
            p.chmod(0o700)
        self.child = self.start_bridge(0)
        # Let the fake process install its TERM handler before preflight.
        time.sleep(.06)
        self.thread = threading.Thread(target=self.supervise, daemon=True)
        self.thread.start()

    @contextlib.contextmanager
    def state(self):
        import fcntl
        with (self.root / 'state.lock').open('a') as lock:
            fcntl.flock(lock, fcntl.LOCK_EX)
            d = json.loads((self.root / 'state.json').read_text())
            yield d
            p = self.root / 'state.parent.tmp'
            p.write_text(json.dumps(d))
            p.replace(self.root / 'state.json')

    def start_bridge(self, index):
        p = subprocess.Popen([sys.executable, '-I', str(self.root / 'bridge.py'), str(index)],
                             env=self.env, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        self.processes.append(p)
        with self.state() as d:
            d['pid'] = p.pid
            d['instance'] = index
        return p

    def supervise(self):
        index = 0
        consumed = 0
        while not self.stop.wait(.002):
            # Optional delayed reaping produces a real process-observation timeout.
            if self.config.get('kill_death_timeout') and index == 1:
                with self.state() as d:
                    if d['kicks'] >= 1:
                        continue
            rc = self.child.poll() if self.child else None
            if self.child and rc is not None:
                with self.state() as d:
                    d['pid'] = 0
                    d['last_signal'] = -rc if rc < 0 else 0
                self.child = None
                if self.config.get('already_running'):
                    index += 1
                    self.child = self.start_bridge(index)
            with self.state() as d:
                kicks = d['kicks']
            if kicks > consumed:
                consumed = kicks
                if self.child is None:
                    index += 1
                    self.child = self.start_bridge(index)

    def run(self):
        return subprocess.run(['/bin/sh', str(ENTRY), '--test-root', str(self.root)],
                              env=self.env, text=True, capture_output=True, timeout=20)

    def close(self):
        self.stop.set()
        self.thread.join(timeout=2)
        for p in self.processes:
            if p.poll() is None:
                p.terminate()
                try:
                    p.wait(timeout=.15)
                except subprocess.TimeoutExpired:
                    p.kill()
                    p.wait(timeout=2)
        self.temp.cleanup()


class RetentionRunTests(unittest.TestCase):
    def exercise(self, config=None, failure=None, signals=None):
        f = Fixture(config or {})
        try:
            r = f.run()
            events = (f.root / 'evidence/events.tsv').read_text()
            raw = (f.root / 'evidence/log-captured.bin').read_bytes()
            self.assertEqual(r.returncode, 1 if failure else 0, (r.stdout, r.stderr, events[-4000:]))
            if failure:
                self.assertIn(failure, events)
                self.assertNotIn('\tterminal_pass\t', events)
            else:
                self.assertIn('\tterminal_pass\t', events)
                self.assertEqual(events.count('\tcase_pass\t'), 2)
            if signals is not None:
                self.assertEqual(events.count('\tsignal_requested\t'), signals, events[-4000:])
            self.assertIn(str(HISTORY_SIZE) + '\tcapture=new-bytes-only', events)
            self.assertNotIn(b'historical prior daemon', raw)
            self.assertLess(len(raw), 270_000)
            with f.state() as d:
                commands = list(d['commands'])
            self.assertTrue(all(c == ['print', 'system/org.bigsurf.bluetooth'] or
                                c == ['kickstart', 'system/org.bigsurf.bluetooth'] for c in commands))
            return events
        finally:
            f.close()

    def test_real_shell_passes_both_cases_with_34246817_byte_history(self):
        events = self.exercise(signals=2)
        self.assertIn('\trestart_request\tterm\t', events)
        self.assertIn('\trestart_request\tkill\t', events)

    def test_registry_id_comes_from_the_service_node_not_the_subtree(self):
        # `ioreg -a -r -c BigSurfBluetooth` dumps the subtree: the parent node also defines IORegistryEntryID, so a
        # dump-wide scan is ambiguous. The service's ID is the one in the node that carries FirmwareRunning.
        self.exercise({'multi_node': True}, signals=2)

    def test_service_without_verbose_passes_and_reports_hci_absent(self):
        # The installed job runs `bigsurf-btusb-launch --service`; every acceptance line is logged without --verbose,
        # so the run passes and the two HCI 0x0c03 counters are reported absent rather than as zero resets.
        events = self.exercise({'no_hci': True}, signals=2)
        self.assertIn('\tservice_verbose\tabsent', events)
        self.assertIn('absent (not verbose)', events)
        self.assertNotIn('\tterminal_failure\treset_generation_unreconciled', events)

    def test_actual_reset_exchange_accounts_for_generation(self):
        for case in (1, 2):
            with self.subTest(case=case):
                self.exercise({'reset_case': case}, signals=2)

    def test_keepalive_wins_without_an_extra_stop(self):
        self.exercise({'already_running': True}, signals=2)

    def test_online_boundary_rejects_active_reset_before_signal(self):
        self.exercise({'recovering': True}, 'unhealthy', signals=0)

    def test_command_timeout_before_either_case(self):
        for label, count in [('baseline-status', 0), ('term-before-status', 0),
                             ('term-after-status', 1), ('kill-before-status', 1),
                             ('kill-after-status', 2)]:
            with self.subTest(label=label):
                self.exercise({'hang_label': label}, 'command_timeout', signals=count)

    def test_term_death_timeout_stops_without_crash_case(self):
        self.exercise({'term_timeout': True}, 'death_deadline', signals=1)

    def test_kill_death_observation_timeout(self):
        self.exercise({'kill_death_timeout': True}, 'death_deadline', signals=2)

    def test_missing_bind_times_out_after_each_case(self):
        for case in (1, 2):
            with self.subTest(case=case):
                self.exercise({'no_bind_case': case}, 'bind_deadline', signals=case)

    def test_missing_actual_receive_cannot_pass_on_forwarded_reply(self):
        for case in (1, 2):
            with self.subTest(case=case):
                self.exercise({'missing_hci_case': case}, 'functional_deadline', signals=case)

    def test_error_hci_status_cannot_pass(self):
        self.exercise({'bad_hci_case': 1}, 'functional_deadline', signals=1)

    def test_unaccounted_generation_rejected(self):
        self.exercise({'unaccounted_generation_case': 1}, 'reset_generation_unreconciled', signals=1)

    def test_replacement_service_uuid_and_firmware_counter_are_stable(self):
        for field in ('service_change_case', 'uuid_change_case', 'attempt_change_case'):
            with self.subTest(field=field):
                self.exercise({field: 1}, 'retention_changed', signals=1)

    def test_log_limits_and_truncation_fail_without_second_signal(self):
        for config, failure in [({'flood_case': 1}, 'log_snapshot_size_limit'),
                                ({'total_flood_case': 1}, 'log_total_capture_limit'),
                                ({'truncate_case': 1}, 'log_rotated_or_truncated')]:
            with self.subTest(config=config):
                self.exercise(config, failure, signals=1)

    def test_replacement_must_be_the_expected_bridge_executable(self):
        self.exercise({'wrong_path_case': 1}, 'unexpected_executable', signals=1)

    def test_injected_pid_cannot_signal_an_unrelated_process(self):
        sentinel = subprocess.Popen([sys.executable, '-c', 'import time; time.sleep(30)'])
        try:
            self.exercise({'override_pid': sentinel.pid}, 'test_target_not_fixture_process', signals=0)
            self.assertIsNone(sentinel.poll())
        finally:
            sentinel.terminate()
            sentinel.wait(timeout=2)

    def test_test_root_requires_explicit_owner_only_guard(self):
        with tempfile.TemporaryDirectory() as d:
            r = subprocess.run(['/bin/sh', str(ENTRY), '--test-root', d], text=True, capture_output=True)
            self.assertNotEqual(r.returncode, 0)
            self.assertIn('missing test guard', r.stderr)


if __name__ == '__main__':
    unittest.main()
