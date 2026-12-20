"""Exercise the two-channel switch benchmark without a GPU or a live desktop."""
import io
import runpy
import struct
import unittest
from pathlib import Path


ROOT = Path(__file__).resolve().parents[1] / 'tools' / 'windows-ci' / 'live'
fixture = runpy.run_path(str(ROOT / 'switch_fixture.py'))
metrics = runpy.run_path(str(ROOT / 'switch_check.py'))


class LiveSwitchTests(unittest.TestCase):
    def test_exact_key_chord(self):
        update = struct.pack('>BBHHHH', 3, 1, 0, 0, 640, 400)
        events = [struct.pack('>BBxxI', 4, down, key) for down, key in (
            (1, 0xffeb), (1, 0xff09), (0, 0xff09), (0, 0xffeb))]
        stream = io.BytesIO(update+b''.join(events))
        self.assertEqual(fixture['request'](stream.read, 1, [], b''), 1)
        self.assertFalse(stream.read())
        with self.assertRaises(ValueError):
            fixture['request'](io.BytesIO(update+b''.join(events[1:3])).read, 1, [], b'')

    def test_pointer_must_press_and_release_outside_window(self):
        def request(x, release, y):
            packet = struct.pack('>BBHHHH', 3, 1, 0, 0, 640, 400)
            packet += struct.pack('>BBHHBBHH', 5, 1, x, y, 5, 0, release, y)
            return fixture['request'](io.BytesIO(packet).read, 11, [], b'')
        for expected, x in enumerate((100, 320, 520)):
            self.assertEqual(request(x, x, 390), expected)
        with self.assertRaises(ValueError):
            request(320, 320, 60)
        with self.assertRaises(ValueError):
            request(320, 520, 390)

    def test_stale_or_expired_never_count_as_early_exact(self):
        base = dict(actual=1, predicted=1, off_ms=102, auto_ms=103, preview_ms=20,
                    focus_ms=18, rfb_ms=100, copy_ms=.1, changed_pixels=0, expired=0)
        rows = [base, dict(base, changed_pixels=1), dict(base, expired=1),
                dict(base, predicted=0, preview_ms=0), dict(base, predicted=2, preview_ms=0)]
        result = metrics['summarize'](rows)
        self.assertEqual(result['n'], 5)
        self.assertEqual(result['hits'], 3)
        self.assertEqual(result['wrong_suppressed'], 1)
        self.assertEqual(result['abstain'], 1)
        self.assertEqual(result['early'], 3)
        self.assertEqual(result['early_exact'], 1)
        self.assertEqual(result['paired_first_saved_ms']['median'], 82)
        self.assertEqual(result['paired_exact_saved_ms']['median'], -1)
        self.assertEqual(result['auto_final_ms']['median'], 103)
