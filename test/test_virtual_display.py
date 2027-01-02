import json
import os
import socket
import subprocess
import sys
import time
import unittest


REPO_ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
HELPER_BIN = os.path.join(REPO_ROOT, "mac_mirror_helper", "mac-mirror-helper")


def read_snapshot_until(sock, predicate, timeout=5.0):
    sock.settimeout(0.5)
    buf = b""
    deadline = time.monotonic() + timeout
    last_snap = None
    while time.monotonic() < deadline:
        try:
            chunk = sock.recv(65536)
            if not chunk:
                break
            buf += chunk
        except socket.timeout:
            continue
        while b"\n" in buf:
            line, buf = buf.split(b"\n", 1)
            line = line.strip()
            if not line:
                continue
            try:
                obj = json.loads(line.decode("utf-8"))
            except Exception:
                continue
            if "screen_w" in obj and "screen_h" in obj:
                last_snap = obj
                if predicate(obj):
                    return obj
    return last_snap


@unittest.skipUnless(sys.platform == "darwin" and os.path.exists(HELPER_BIN), "macOS helper binary required")
class VirtualDisplayHelperTests(unittest.TestCase):
    def setUp(self):
        # Pick an ephemeral free port for the test helper instance.
        s = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        s.bind(("127.0.0.1", 0))
        self.port = s.getsockname()[1]
        s.close()

        self.proc = subprocess.Popen(
            [HELPER_BIN, "--bind", "127.0.0.1", "--port", str(self.port), "--no-audio"],
            stdout=subprocess.DEVNULL,
            stderr=subprocess.PIPE,
        )
        # Wait for listener to come up.
        deadline = time.monotonic() + 5.0
        connected = False
        while time.monotonic() < deadline:
            try:
                probe = socket.create_connection(("127.0.0.1", self.port), timeout=0.3)
                probe.close()
                connected = True
                break
            except OSError:
                time.sleep(0.05)
        self.assertTrue(connected, "mac-mirror-helper failed to start listening")

    def tearDown(self):
        if self.proc.poll() is None:
            self.proc.terminate()
            try:
                self.proc.wait(timeout=3.0)
            except subprocess.TimeoutExpired:
                self.proc.kill()
                self.proc.wait(timeout=2.0)
        if self.proc.stderr is not None:
            self.proc.stderr.close()

    def test_set_resize_clear_and_disconnect_restore(self):
        with socket.create_connection(("127.0.0.1", self.port), timeout=3.0) as sock:
            initial = read_snapshot_until(sock, lambda s: s.get("screen_w", 0) > 0, timeout=3.0)
            self.assertIsNotNone(initial)
            orig_w = initial["screen_w"]
            orig_h = initial["screen_h"]

            # 1. Request 2560x1440 HiDPI (2x) -> logical 1280x720 @ 2.0 scale.
            sock.sendall(b'{"cmd":"set_display","w":2560,"h":1440,"scale":2}\n')
            hidpi = read_snapshot_until(
                sock,
                lambda s: abs(s.get("screen_w", 0) - 1280.0) <= 2.0
                and abs(s.get("screen_h", 0) - 720.0) <= 2.0
                and abs(s.get("scale", 0) - 2.0) <= 0.1,
                timeout=5.0,
            )
            self.assertIsNotNone(hidpi)
            self.assertAlmostEqual(hidpi["screen_w"], 1280.0, delta=2.0)
            self.assertAlmostEqual(hidpi["screen_h"], 720.0, delta=2.0)
            self.assertAlmostEqual(hidpi["scale"], 2.0, delta=0.1)

            # 2. Resize in-place to 1600x900 1x -> logical 1600x900 @ 1.0 scale.
            sock.sendall(b'{"cmd":"set_display","w":1600,"h":900,"scale":1}\n')
            resized = read_snapshot_until(
                sock,
                lambda s: abs(s.get("screen_w", 0) - 1600.0) <= 2.0
                and abs(s.get("screen_h", 0) - 900.0) <= 2.0
                and abs(s.get("scale", 0) - 1.0) <= 0.1,
                timeout=5.0,
            )
            self.assertIsNotNone(resized)
            self.assertAlmostEqual(resized["screen_w"], 1600.0, delta=2.0)
            self.assertAlmostEqual(resized["screen_h"], 900.0, delta=2.0)
            self.assertAlmostEqual(resized["scale"], 1.0, delta=0.1)

            # 3. Explicit clear_display restores original display.
            sock.sendall(b'{"cmd":"clear_display"}\n')
            restored = read_snapshot_until(
                sock,
                lambda s: abs(s.get("screen_w", 0) - orig_w) <= 2.0
                and abs(s.get("screen_h", 0) - orig_h) <= 2.0,
                timeout=5.0,
            )
            self.assertIsNotNone(restored)
            self.assertAlmostEqual(restored["screen_w"], orig_w, delta=2.0)
            self.assertAlmostEqual(restored["screen_h"], orig_h, delta=2.0)

            # 4. Recreate virtual display then abruptly disconnect socket -> auto-cleanup!
            sock.sendall(b'{"cmd":"set_display","w":1440,"h":900,"scale":1}\n')
            recreated = read_snapshot_until(
                sock,
                lambda s: abs(s.get("screen_w", 0) - 1440.0) <= 2.0
                and abs(s.get("screen_h", 0) - 900.0) <= 2.0,
                timeout=5.0,
            )
            self.assertIsNotNone(recreated)
            self.assertAlmostEqual(recreated["screen_w"], 1440.0, delta=2.0)

        # Wait briefly for helper to observe EOF and release the virtual display.
        time.sleep(0.6)
        with socket.create_connection(("127.0.0.1", self.port), timeout=3.0) as sock2:
            after_disconnect = read_snapshot_until(
                sock2,
                lambda s: abs(s.get("screen_w", 0) - orig_w) <= 2.0
                and abs(s.get("screen_h", 0) - orig_h) <= 2.0,
                timeout=5.0,
            )
            self.assertIsNotNone(after_disconnect)
            self.assertAlmostEqual(after_disconnect["screen_w"], orig_w, delta=2.0)
            self.assertAlmostEqual(after_disconnect["screen_h"], orig_h, delta=2.0)


if __name__ == "__main__":
    unittest.main()
