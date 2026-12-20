"""Check both directions of the live fixture without a Mac window or Cloud VM."""
import runpy
import struct
import unittest
from pathlib import Path


ROOT = Path(__file__).resolve().parents[1] / 'tools' / 'windows-ci' / 'live'
fixture = runpy.run_path(str(ROOT / 'fixture.py'))
metrics = runpy.run_path(str(ROOT / 'scroll_check.py'))


class ScrollFixtureTests(unittest.TestCase):
    def test_wire_overlap_and_entering_strip(self):
        pitch = 640 * 4
        document = b''.join(struct.pack('<I', y) * 640 for y in range(600))
        previous = document[100*pitch:500*pitch]
        for dy in (48, -48, 32, -32, 36, 16):
            with self.subTest(dy=dy):
                current = document[(100+dy)*pitch:(500+dy)*pitch]
                packet = fixture['update'](current, dy, True)
                self.assertEqual(struct.unpack_from('>BBH', packet), (0, 0, 2))
                x, y, w, h, enc, px, py = struct.unpack_from('>HHHHiHH', packet, 4)
                self.assertEqual((x, w, h, enc, px), (0, 640, 400-abs(dy), 1, 0))
                decoded = bytearray(previous)
                decoded[y*pitch:(y+h)*pitch] = previous[py*pitch:(py+h)*pitch]
                x, y, w, h, enc = struct.unpack_from('>HHHHi', packet, 20)
                self.assertEqual((x, w, h, enc), (0, 640, abs(dy), 0))
                self.assertEqual(len(packet), 32+h*pitch)
                decoded[y*pitch:(y+h)*pitch] = packet[32:]
                self.assertEqual(decoded, current)
                raw = fixture['update'](current, dy, False)
                self.assertEqual(struct.unpack_from('>BBHHHHHi', raw), (0, 0, 1, 0, 0, 640, 400, 0))
                self.assertEqual(raw[16:], current)

    def test_schedule_and_bounds(self):
        pos = [0, 0]
        moves = []
        for step in range(1, 97):
            index = (step//6) % 2
            dy = fixture['movement'](step, index, True)
            pos[index] += dy
            self.assertTrue(0 <= pos[index] <= 2000)
            self.assertEqual(dy == 0, step % 6 == 0)
            self.assertEqual(dy < 0, step % 6 == 4)
            moves.append(dy)
        self.assertEqual(moves[:48], moves[48:])
        self.assertEqual(set(moves), {0, 32, -32, 48, -48, 36, 16})
        self.assertEqual(moves.count(0), 16)
        self.assertEqual(sum(fixture['movement'](i, 0, False) for i in range(31)), 24*48)

    def test_nearest_rank_and_empty_subset(self):
        distribution = metrics['distribution']
        self.assertEqual(distribution(range(40, 0, -1)), dict(n=40, median=20.5, p95=38))
        self.assertIsNone(distribution([]))
