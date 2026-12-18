#!/usr/bin/env python3
"""tools/surface.py audio-tone (#981), audio-ps0 (#859) and audio-ceiling (#983): the owner-present guards, and the root scripts they
send, run here with sh in place of the Surface: the real helper (tools/surface-audio-command.py) runs from the script's
heredoc and finds no BigSurfAudioDriver service on this Mac. Nothing contacts the Surface."""
import contextlib
import importlib.util
import io
from pathlib import Path
import subprocess
import unittest

ROOT = Path(__file__).resolve().parents[2]


def load_surface():
    spec = importlib.util.spec_from_file_location('surface_audio_under_test', ROOT / 'tools/surface.py')
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


S = load_surface()


class Sent:
    """root_sh's stand-in: keeps every script and runs it with the local sh."""

    def __init__(self):
        self.scripts, self.outputs = [], []

    def __call__(self, script, timeout=None, capture=False):
        self.scripts.append(script)
        result = subprocess.run(['/bin/sh'], input=script, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=60)
        self.outputs.append(result.stdout.decode())
        return result


def call(function, *args):
    sent = Sent()
    original, S.root_sh = S.root_sh, sent
    try:
        with contextlib.redirect_stderr(io.StringIO()) as err:
            rc = function(*args)
    finally:
        S.root_sh = original
    return rc, sent, err.getvalue()


class AudioTone(unittest.TestCase):
    def test_refused_without_owner_present(self):
        rc, sent, err = call(S.audio_tone, False)
        self.assertEqual(rc, 2)
        self.assertEqual(sent.scripts, [])
        self.assertIn('--owner-present', err)

    def test_sends_the_one_tone_command(self):
        rc, sent, _ = call(S.audio_tone, True)
        self.assertEqual(len(sent.scripts), 1)
        text = sent.scripts[0].decode()
        self.assertEqual(text.count('/usr/bin/python3 -I - BigSurfAudioTone true <<'), 1)
        self.assertIn((ROOT / 'tools/surface-audio-command.py').read_text(), text)
        # The helper ran from the heredoc: this Mac has no BigSurfAudioDriver service (rc 3), and the script
        # still printed what ioreg holds.
        self.assertEqual(rc, 3)
        self.assertIn('audio-command: no BigSurfAudioDriver service', sent.outputs[0])
        self.assertIn('audio: no BigSurfAudioTone or BigSurfAudioCeiling key', sent.outputs[0])


class AudioPs0(unittest.TestCase):
    def test_refused_without_owner_present(self):
        rc, sent, err = call(S.audio_ps0, False)
        self.assertEqual(rc, 2)
        self.assertEqual(sent.scripts, [])
        self.assertIn('--owner-present', err)

    def test_sends_the_one_ps0_command_and_no_tone(self):
        with contextlib.redirect_stdout(io.StringIO()) as out:
            rc, sent, _ = call(S.audio_ps0, True)
        self.assertEqual(len(sent.scripts), 1)
        text = sent.scripts[0].decode()
        self.assertEqual(text.count('/usr/bin/python3 -I - BigSurfAudioPS0 true <<'), 1)
        self.assertNotIn('BigSurfAudioTone true', text)
        self.assertIn((ROOT / 'tools/surface-audio-command.py').read_text(), text)
        # The helper ran from the heredoc: this Mac has no BigSurfAudioDriver service (rc 3). Nothing ran, so the
        # verdict is not a pass.
        self.assertEqual(rc, 3)
        self.assertIn('audio-command: no BigSurfAudioDriver service', sent.outputs[0])
        self.assertIn('audio-ps0: NOT RUN', out.getvalue())
        self.assertNotIn('PASS', out.getvalue())

    @staticmethod
    def key(result='ok', phase='ok', latched=0, differ=0, listed=''):
        return ('    |   "BigSurfAudioPS0" = {"Result"="%s","FaultLatched"=%d,"PS0Phase"="%s","PS0PhasePDE23During"=0,'
                '"PS0PhaseReadbackMismatches"=%d,"MuteAfterPS3L"=1,"MuteAfterPS3R"=1,"PDE23AfterPS3"=3,'
                '"Amplifier"={"PS0BlockMismatches"=%d,"PS0BlockMismatchList"=(%s)}}\n'
                % (result, latched, phase, differ, differ, listed))

    def test_a_readback_difference_alone_is_a_pass_with_the_difference_printed(self):
        # 0xd172 written 0x2a and read back 0x2b: a reading, not a stop.
        passed, line = S.audio_ps0_verdict(self.key(differ=1, listed='{"Index"=307,"Address"=53618,"Written"=42,"Read"=43}'))
        self.assertTrue(passed)
        self.assertIn('audio-ps0: PASS', line)
        self.assertIn('0xd172 wrote 0x2a read 0x2b', line)
        self.assertTrue(S.audio_ps0_verdict(self.key())[0])

    def test_a_failed_phase_or_a_latched_fault_is_not_a_pass(self):
        for text in (self.key(result='failed', phase='write-failed', latched=1), self.key(latched=1),
                     self.key(result='failed', phase='readback-failed', latched=1, differ=1,
                              listed='{"Index"=307,"Address"=53618,"Written"=42,"Read"=43}')):
            passed, line = S.audio_ps0_verdict(text)
            self.assertFalse(passed)
            self.assertIn('audio-ps0: FAIL', line)
            self.assertIn('Do not run audio-tone', line)


class AudioFault(unittest.TestCase):
    def test_clear_refused_without_owner_present(self):
        rc, sent, err = call(S.audio_fault, 'clear', False)
        self.assertEqual(rc, 2)
        self.assertEqual(sent.scripts, [])
        self.assertIn('--owner-present', err)

    def test_clear_sends_the_one_command(self):
        rc, sent, _ = call(S.audio_fault, 'clear', True)
        self.assertEqual(len(sent.scripts), 1)
        self.assertEqual(sent.scripts[0].decode().count('/usr/bin/python3 -I - BigSurfAudioFaultClear true <<'), 1)


class AudioCeiling(unittest.TestCase):
    def test_raise_refused_without_owner_present(self):
        for units in (4, 1):
            rc, sent, err = call(S.audio_ceiling, 'raise', False, units)
            self.assertEqual((rc, sent.scripts), (2, []))
            self.assertIn('--owner-present', err)

    def test_raise_refuses_more_than_the_kext_takes(self):
        for units in (0, 5, 8, 80, -1):
            rc, sent, _ = call(S.audio_ceiling, 'raise', True, units)
            self.assertEqual((rc, sent.scripts), (2, []), units)

    def test_one_raise_is_one_request(self):
        for units in (4, 2):
            rc, sent, _ = call(S.audio_ceiling, 'raise', True, units)
            self.assertEqual(len(sent.scripts), 1)
            text = sent.scripts[0].decode()
            self.assertEqual(text.count(f'/usr/bin/python3 -I - BigSurfAudioCeilingRaise {units} <<'), 1)
            # Nothing after the one request repeats or waits for another: no loop, no sleep.
            tail = text.split('BIGSURF_AUDIO_COMMAND')[-1]
            self.assertNotIn('sleep', tail)
            self.assertNotIn('while', tail)
            self.assertEqual(rc, 3)   # the helper ran here: no BigSurfAudioDriver service on this Mac

    def test_raise_to_packs_exact_expected_and_target_levels(self):
        rc, sent, _ = call(S.audio_ceiling, 'raise', True, 4, 0, 4, 8)
        self.assertEqual(len(sent.scripts), 1)
        self.assertIn('/usr/bin/python3 -I - BigSurfAudioCeilingRaiseTo 1032 <<', sent.scripts[0].decode())
        self.assertEqual(rc, 3)

    def test_raise_to_refuses_unbounded_or_unconfirmed_requests(self):
        for owner, base, target in ((False, 4, 8), (True, None, 8), (True, 4, None),
                                    (True, -1, 1), (True, 4, 9), (True, 4, 4), (True, 78, 81)):
            rc, sent, _ = call(S.audio_ceiling, 'raise', owner, 4, 0, base, target)
            self.assertEqual((rc, sent.scripts), (2, []), (owner, base, target))

    def test_lower_needs_no_flag_and_show_sends_no_command(self):
        rc, sent, _ = call(S.audio_ceiling, 'lower', False, 4, 12)
        self.assertEqual(sent.scripts[0].decode().count('/usr/bin/python3 -I - BigSurfAudioCeilingLower 12 <<'), 1)
        self.assertEqual(rc, 3)
        for above_the_cap in (81, 255):
            rc, sent, _ = call(S.audio_ceiling, 'lower', False, 4, above_the_cap)
            self.assertEqual((rc, sent.scripts), (2, []))
        rc, sent, _ = call(S.audio_ceiling, 'show')
        self.assertNotIn('python3', sent.scripts[0].decode())
        self.assertIn('audio: no BigSurfAudioTone or BigSurfAudioCeiling key', sent.outputs[0])


if __name__ == '__main__':
    unittest.main()
