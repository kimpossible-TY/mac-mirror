"""End-to-end tests for mac-mirror Plugin Architecture v1 (Phases 1-4)."""

from __future__ import annotations

import json
import os
import shutil
import socket
import stat
import subprocess
import sys
import tempfile
import time
import unittest
from pathlib import Path


REPO_ROOT = Path(__file__).resolve().parents[1]
HELPER_DIR = REPO_ROOT / "mac_mirror_helper"
FREEFALL_PLUGIN_DIR = REPO_ROOT / "plugins" / "freefall"


def _pick_free_port() -> int:
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
        s.bind(("127.0.0.1", 0))
        return int(s.getsockname()[1])


def _read_lines(sock: socket.socket, timeout_s: float = 3.0) -> list[dict]:
    sock.settimeout(timeout_s)
    chunks: list[bytes] = []
    try:
        while True:
            data = sock.recv(4096)
            if not data:
                break
            chunks.append(data)
            if b"\n" in data:
                break
    except socket.timeout:
        pass
    out: list[dict] = []
    for raw in b"".join(chunks).splitlines():
        if raw.strip():
            out.append(json.loads(raw.decode("utf-8")))
    return out


class LineReader:
    def __init__(self, sock: socket.socket) -> None:
        self.sock = sock
        self.buf = b""

    def recv_matching(self, predicate, timeout_s: float = 4.0) -> dict | None:
        deadline = time.monotonic() + timeout_s
        while time.monotonic() < deadline:
            while b"\n" in self.buf:
                raw, self.buf = self.buf.split(b"\n", 1)
                if raw.strip():
                    obj = json.loads(raw.decode("utf-8"))
                    if predicate(obj):
                        return obj
            rem = max(0.05, deadline - time.monotonic())
            self.sock.settimeout(min(0.25, rem))
            try:
                data = self.sock.recv(8192)
                if not data:
                    return None
                self.buf += data
            except socket.timeout:
                continue
        return None


@unittest.skipUnless(sys.platform == "darwin", "macOS-only Swift PluginBroker & Freefall plugin tests")
class TestPluginArchitecture(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        if not shutil.which("swiftc"):
            raise unittest.SkipTest("swiftc not available")
        cls._tmpdir = tempfile.TemporaryDirectory()
        cls.tmp = Path(cls._tmpdir.name)
        cls.helper_bin = cls.tmp / "mac-mirror-helper"
        cls.freefall_bin = cls.tmp / "freefall-plugin"

        b1 = subprocess.run(
            ["bash", str(HELPER_DIR / "build.sh"), str(cls.helper_bin)],
            capture_output=True,
            text=True,
            timeout=120,
            check=False,
        )
        assert b1.returncode == 0, f"helper build failed:\n{b1.stdout}\n{b1.stderr}"
        assert "warning:" not in b1.stderr, f"unexpected helper Swift warnings:\n{b1.stderr}"

        b2 = subprocess.run(
            ["bash", str(FREEFALL_PLUGIN_DIR / "build.sh"), str(cls.freefall_bin)],
            capture_output=True,
            text=True,
            timeout=120,
            check=False,
        )
        assert b2.returncode == 0, f"freefall-plugin build failed:\n{b2.stdout}\n{b2.stderr}"
        assert "warning:" not in b2.stderr, f"unexpected freefall-plugin Swift warnings:\n{b2.stderr}"

    @classmethod
    def tearDownClass(cls) -> None:
        cls._tmpdir.cleanup()

    def _make_env(self, home: Path, sock_path: Path) -> dict[str, str]:
        env = os.environ.copy()
        env["MAC_MIRROR_PLUGIN_HOME"] = str(home)
        env["MAC_MIRROR_LEARNING_HOME"] = str(home)
        env["MAC_MIRROR_PLUGIN_SOCK"] = str(sock_path)
        return env

    def _start_helper(self, home: Path, sock_path: Path) -> tuple[subprocess.Popen, int]:
        port = _pick_free_port()
        proc = subprocess.Popen(
            [
                str(self.helper_bin),
                "--bind", "127.0.0.1",
                "--port", str(port),
                "--no-audio",
            ],
            env=self._make_env(home, sock_path),
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
        )
        deadline = time.monotonic() + 5.0
        while time.monotonic() < deadline:
            if proc.poll() is not None:
                out, err = proc.communicate()
                self.fail(f"helper exited early: {out!r} / {err!r}")
            try:
                with socket.create_connection(("127.0.0.1", port), timeout=0.2):
                    return proc, port
            except OSError:
                time.sleep(0.05)
        proc.terminate()
        self.fail("helper did not start listening")

    def _stop_helper(self, proc: subprocess.Popen) -> None:
        if proc.poll() is None:
            proc.terminate()
            try:
                proc.wait(timeout=3.0)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait(timeout=2.0)
        if proc.stdout is not None:
            proc.stdout.close()
        if proc.stderr is not None:
            proc.stderr.close()

    def test_freefall_plugin_self_test(self) -> None:
        res = subprocess.run(
            [str(self.freefall_bin), "--self-test"],
            capture_output=True,
            text=True,
            timeout=15,
            check=False,
        )
        self.assertEqual(res.returncode, 0, f"{res.stdout}\n{res.stderr}")
        self.assertIn("FreefallPluginSelfTest: PASSED", res.stdout)

    def test_cli_list_enable_disable_and_permissions(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            home = Path(td)
            pdir = home / "plugins" / "decl-demo"
            pdir.mkdir(parents=True)
            (pdir / "manifest.json").write_text(json.dumps({
                "id": "decl-demo",
                "name": "Declarative Demo",
                "version": "1.0.0",
                "scope": "global",
                "match_bundles": ["*"],
                "capabilities": ["input.profile"],
                "input_profile": {"magic_typing": "off"},
            }), "utf-8")
            env = self._make_env(home, Path(f"/tmp/mm-pb-cli-{os.getpid()}.sock"))

            # Default OFF
            r1 = subprocess.run([str(self.helper_bin), "--plugins-list"], env=env, capture_output=True, text=True, check=True)
            data1 = json.loads(r1.stdout)
            self.assertEqual(len(data1["plugins"]), 1)
            self.assertFalse(data1["plugins"][0]["enabled"])

            subprocess.run([str(self.helper_bin), "--plugin-enable", "decl-demo"], env=env, check=True, capture_output=True)
            cfg_mode = stat.S_IMODE((home / "plugins-config.json").stat().st_mode)
            self.assertEqual(cfg_mode, 0o600)

            r2 = subprocess.run([str(self.helper_bin), "--plugins-list"], env=env, capture_output=True, text=True, check=True)
            self.assertTrue(json.loads(r2.stdout)["plugins"][0]["enabled"])

            subprocess.run([str(self.helper_bin), "--plugin-disable", "decl-demo"], env=env, check=True, capture_output=True)
            r3 = subprocess.run([str(self.helper_bin), "--plugins-list"], env=env, capture_output=True, text=True, check=True)
            self.assertFalse(json.loads(r3.stdout)["plugins"][0]["enabled"])

    def test_legacy_isolation_and_declarative_profile_forwarding(self) -> None:
        sock_path = Path(f"/tmp/mm-pb-decl-{os.getpid()}-{int(time.time())}.sock")
        with tempfile.TemporaryDirectory() as td:
            home = Path(td)
            pdir = home / "plugins" / "decl-demo"
            pdir.mkdir(parents=True)
            (pdir / "manifest.json").write_text(json.dumps({
                "id": "decl-demo",
                "name": "Declarative Demo",
                "version": "1.0.0",
                "scope": "global",
                "match_bundles": ["*"],
                "capabilities": ["input.profile"],
                "input_profile": {
                    "magic_typing": "off",
                    "key_rules": [{"from": "F9", "kind": "trigger_action", "action_id": "ping"}],
                },
            }), "utf-8")
            env = self._make_env(home, sock_path)
            subprocess.run([str(self.helper_bin), "--plugin-enable", "decl-demo"], env=env, check=True, capture_output=True)

            proc, port = self._start_helper(home, sock_path)
            try:
                # Verify Unix socket permissions 0600
                self.assertEqual(stat.S_IMODE(sock_path.stat().st_mode), 0o600)

                # Legacy viewer (NO plugin_hello) must NOT receive pv:1 lines
                with socket.create_connection(("127.0.0.1", port), timeout=2.0) as legacy_sock:
                    time.sleep(0.3)
                    msgs = _read_lines(legacy_sock, timeout_s=0.4)
                    self.assertTrue(len(msgs) >= 1)
                    self.assertTrue(all("pv" not in m for m in msgs), f"legacy viewer leaked pv:1: {msgs}")

                # Modern viewer sends plugin_hello -> receives pv:1 profile without "v" or "match_bundles"
                with socket.create_connection(("127.0.0.1", port), timeout=2.0) as modern_sock:
                    modern_sock.sendall(b'{"cmd":"plugin_hello","pv":1,"caps":["ui.card","input.profile"]}\n')
                    reader = LineReader(modern_sock)
                    prof = reader.recv_matching(
                        lambda m: m.get("type") == "plugin.input.profile" and m.get("plugin") == "decl-demo",
                        timeout_s=3.0,
                    )
                    self.assertIsNotNone(prof, "expected declarative plugin.input.profile")
                    self.assertEqual(prof.get("pv"), 1)
                    self.assertNotIn("v", prof)
                    self.assertNotIn("match_bundles", prof)
                    self.assertEqual(prof.get("scope"), "global")
                    self.assertEqual(prof.get("magic_typing"), "off")
            finally:
                self._stop_helper(proc)
                if sock_path.exists():
                    sock_path.unlink()

    def test_sidecar_lifecycle_crash_clear_and_hot_disable(self) -> None:
        sock_path = Path(f"/tmp/mm-pb-side-{os.getpid()}-{int(time.time())}.sock")
        with tempfile.TemporaryDirectory() as td:
            home = Path(td)
            pdir = home / "plugins" / "mock-sc"
            pdir.mkdir(parents=True)
            marker = home / "sidecar.pid"
            script = pdir / "sidecar.py"
            script.write_text(f"""#!/usr/bin/env python3
import json, os, socket, sys, time
from pathlib import Path
Path({str(marker)!r}).write_text(str(os.getpid()), "utf-8")
s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
s.connect(os.environ["MAC_MIRROR_BROKER_SOCK"])
hello = {{"type":"sidecar.hello","pv":1,"plugin":os.environ["MAC_MIRROR_PLUGIN_ID"],"token":os.environ["MAC_MIRROR_PLUGIN_TOKEN"]}}
s.sendall((json.dumps(hello) + "\\n").encode())
time.sleep(0.05)
card = {{"type":"plugin.ui.upsert","id":"sc1","surface":"badge","title":"Live"}}
s.sendall((json.dumps(card) + "\\n").encode())
buf = b""
while True:
    data = s.recv(4096)
    if not data:
        break
    buf += data
    while b"\\n" in buf:
        raw, buf = buf.split(b"\\n", 1)
        if b'"crash"' in raw:
            sys.exit(42)
""", "utf-8")
            os.chmod(script, 0o755)
            (pdir / "manifest.json").write_text(json.dumps({
                "id": "mock-sc",
                "name": "Mock Sidecar",
                "version": "1.0.0",
                "scope": "global",
                "exec": ["./sidecar.py"],
                "capabilities": ["ui.overlay"],
            }), "utf-8")

            env = self._make_env(home, sock_path)
            subprocess.run([str(self.helper_bin), "--plugin-enable", "mock-sc"], env=env, check=True, capture_output=True)

            proc, port = self._start_helper(home, sock_path)
            try:
                # No subscribed viewer -> lazy start must NOT have spawned sidecar yet
                time.sleep(0.35)
                self.assertFalse(marker.exists(), "sidecar should not spawn without subscribed viewer")

                with socket.create_connection(("127.0.0.1", port), timeout=2.0) as vsock:
                    vsock.sendall(b'{"cmd":"plugin_hello","pv":1,"caps":["ui.badge"]}\n')
                    reader = LineReader(vsock)
                    up = reader.recv_matching(
                        lambda m: m.get("type") == "plugin.ui.upsert" and m.get("plugin") == "mock-sc",
                        timeout_s=4.0,
                    )
                    self.assertIsNotNone(up, "expected mock-sc badge upsert")
                    self.assertTrue(marker.exists())

                    # Trigger crash -> broker must broadcast plugin.ui.clear
                    vsock.sendall(b'{"cmd":"plugin_event","pv":1,"plugin":"mock-sc","kind":"action","surface_id":"sc1","action_id":"crash"}\n')
                    clr = reader.recv_matching(
                        lambda m: m.get("type") == "plugin.ui.clear" and m.get("plugin") == "mock-sc",
                        timeout_s=4.0,
                    )
                    self.assertIsNotNone(clr, "expected plugin.ui.clear after sidecar crash")

                    # Hot disable while running
                    subprocess.run([str(self.helper_bin), "--plugin-disable", "mock-sc"], env=env, check=True, capture_output=True)
                    time.sleep(1.3)
                    status = json.loads((home / "plugins-status.json").read_text("utf-8"))
                    entry = next(p for p in status["plugins"] if p["id"] == "mock-sc")
                    self.assertFalse(entry["enabled"])
            finally:
                self._stop_helper(proc)
                if sock_path.exists():
                    sock_path.unlink()

    def test_freefall_plugin_e2e_mock_ax_bridge(self) -> None:
        sock_path = Path(f"/tmp/mm-pb-ff-{os.getpid()}-{int(time.time())}.sock")
        with tempfile.TemporaryDirectory() as td:
            home = Path(td)
            pdir = home / "plugins" / "freefall"
            pdir.mkdir(parents=True)
            shutil.copy2(self.freefall_bin, pdir / "freefall-plugin")
            os.chmod(pdir / "freefall-plugin", 0o755)

            scenario_file = home / "mock-state.json"
            action_log = home / "actions.ndjson"
            scenario_file.write_text(json.dumps({
                "running": True,
                "label": "Waiting for you",
                "confirm": {
                    "summary": "press cmd+q",
                    "remaining_s": 60,
                    "total_s": 60,
                },
                "action_log": str(action_log),
            }), "utf-8")

            manifest = json.loads((FREEFALL_PLUGIN_DIR / "manifest.json").read_text("utf-8"))
            manifest["exec"] = ["./freefall-plugin", "--mock-scenario", str(scenario_file)]
            (pdir / "manifest.json").write_text(json.dumps(manifest), "utf-8")

            env = self._make_env(home, sock_path)
            subprocess.run([str(self.helper_bin), "--plugin-enable", "freefall"], env=env, check=True, capture_output=True)

            proc, port = self._start_helper(home, sock_path)
            try:
                with socket.create_connection(("127.0.0.1", port), timeout=2.0) as vsock:
                    vsock.sendall(b'{"cmd":"plugin_hello","pv":1,"caps":["ui.card","ui.badge","ui.toast"]}\n')
                    reader = LineReader(vsock)
                    card = reader.recv_matching(
                        lambda m: m.get("type") == "plugin.ui.upsert"
                        and m.get("plugin") == "freefall"
                        and m.get("surface") == "card",
                        timeout_s=4.0,
                    )
                    self.assertIsNotNone(card, "expected Freefall confirm card")
                    self.assertEqual(card.get("body"), "press cmd+q")
                    cid = card["id"]

                    # Send approve immediately; plugin must defer past 0.52s settle window!
                    vsock.sendall((json.dumps({
                        "cmd": "plugin_event",
                        "pv": 1,
                        "plugin": "freefall",
                        "kind": "action",
                        "surface_id": cid,
                        "action_id": "approve",
                    }) + "\n").encode())
                    removed = reader.recv_matching(
                        lambda m: m.get("type") == "plugin.ui.remove"
                        and m.get("plugin") == "freefall"
                        and m.get("id") == cid,
                        timeout_s=4.0,
                    )
                    self.assertIsNotNone(removed, "expected confirm card removal after settled approve")

                    records = [json.loads(ln) for ln in action_log.read_text("utf-8").splitlines() if ln.strip()]
                    self.assertEqual(len(records), 1)
                    self.assertEqual(records[0]["action"], "approve")
                    self.assertEqual(records[0]["outcome"], "ok")
                    self.assertGreaterEqual(records[0]["elapsed_s"], 0.49)

                    # Now present a second confirm and cancel immediately
                    scenario_file.write_text(json.dumps({
                        "running": True,
                        "label": "Waiting for you",
                        "confirm": {
                            "summary": "press cmd+w",
                            "remaining_s": 55,
                            "total_s": 60,
                        },
                        "action_log": str(action_log),
                    }), "utf-8")
                    card2 = reader.recv_matching(
                        lambda m: m.get("type") == "plugin.ui.upsert"
                        and m.get("plugin") == "freefall"
                        and m.get("surface") == "card"
                        and m.get("body") == "press cmd+w",
                        timeout_s=4.0,
                    )
                    self.assertIsNotNone(card2, "expected second Freefall confirm card")
                    cid2 = card2["id"]
                    vsock.sendall((json.dumps({
                        "cmd": "plugin_event",
                        "pv": 1,
                        "plugin": "freefall",
                        "kind": "action",
                        "surface_id": cid2,
                        "action_id": "cancel",
                    }) + "\n").encode())
                    removed2 = reader.recv_matching(
                        lambda m: m.get("type") == "plugin.ui.remove"
                        and m.get("plugin") == "freefall"
                        and m.get("id") == cid2,
                        timeout_s=4.0,
                    )
                    self.assertIsNotNone(removed2, "expected second card removal after cancel")
                    records2 = [json.loads(ln) for ln in action_log.read_text("utf-8").splitlines() if ln.strip()]
                    self.assertEqual(len(records2), 2)
                    self.assertEqual(records2[1]["action"], "cancel")
                    self.assertEqual(records2[1]["outcome"], "ok")
            finally:
                self._stop_helper(proc)
                if sock_path.exists():
                    sock_path.unlink()

    def test_settings_plugins_tab_toggle_persistence(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            home = Path(td)
            pdir = home / "plugins" / "freefall"
            pdir.mkdir(parents=True)
            shutil.copy2(FREEFALL_PLUGIN_DIR / "manifest.json", pdir / "manifest.json")
            driver = Path(td) / "main.swift"
            driver.write_text("""import AppKit
func allViews(_ v: NSView) -> [NSView] { [v] + v.subviews.flatMap(allViews) }
Task { @MainActor in
    try? await Task.sleep(nanoseconds: 1_500_000_000)
    guard let w = NSApp.windows.first(where: { $0.title == "mac-mirror 설정" }),
          let root = w.contentView else { exit(2) }
    let switches = allViews(root).compactMap { $0 as? NSSwitch }
    guard switches.count == 1 else {
        fputs("expected 1 plugin switch, got \\(switches.count)\\n", stderr)
        exit(3)
    }
    switches[0].performClick(nil)
    try? await Task.sleep(nanoseconds: 300_000_000)
    exit(PluginStore.loadConfig().isEnabled("freefall") ? 0 : 4)
}
runLearningCommands()
""", "utf-8")
            test_bin = Path(td) / "settings-plugins-test"
            build = subprocess.run(
                [
                    "swiftc", "-O",
                    str(HELPER_DIR / "LearningStore.swift"),
                    str(HELPER_DIR / "PluginStore.swift"),
                    str(HELPER_DIR / "Settings.swift"),
                    str(driver),
                    "-o", str(test_bin),
                ],
                capture_output=True,
                text=True,
                timeout=120,
                check=False,
            )
            self.assertEqual(build.returncode, 0, f"{build.stdout}\n{build.stderr}")
            env = self._make_env(home, Path(f"/tmp/mm-pb-ui-{os.getpid()}.sock"))
            run = subprocess.run(
                [str(test_bin), "--plugins"],
                env=env,
                capture_output=True,
                text=True,
                timeout=20,
                check=False,
            )
            self.assertEqual(run.returncode, 0, f"plugins UI toggle failed: {run.stdout}\n{run.stderr}")
            self.assertTrue(json.loads((home / "plugins-config.json").read_text("utf-8"))["enabled"]["freefall"])


if __name__ == "__main__":
    unittest.main()
