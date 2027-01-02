"""Tests for MacMirrorAudio.driver, mac-mirror-helper AudioBridge, and audio CLI forwarding."""

from __future__ import annotations

import plistlib
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

import mac_vnc_tunnel as mvt


REPO_ROOT = Path(__file__).resolve().parents[1]
DRIVER_DIR = REPO_ROOT / "mac_mirror_audio_driver"
HELPER_DIR = REPO_ROOT / "mac_mirror_helper"


class TestAudioBridgeAndDriver(unittest.TestCase):
    def test_launcher_forwards_audio_cli_flags(self) -> None:
        parser = mvt.build_parser()
        args = parser.parse_args(
            [
                "--connect",
                "--host",
                "100.64.0.10",
                "--audio-port",
                "5912",
                "--no-speaker",
                "--no-mic",
                "--video-ssh", "test-mac",
            ]
        )
        captured: dict[str, object] = {}

        def fake_launch(
            viewer_exe: Path,
            target_host: str,
            target_port: int,
            socks_host: str,
            socks_port: int,
            state_dir: Path,
            extra_args: list[str] | None = None,
            video_ssh: str = "",
        ) -> object:
            captured["video_ssh"] = video_ssh
            captured["extra_args"] = list(extra_args or [])
            return mock.MagicMock()

        with (
            mock.patch.object(mvt, "find_tailscale_binaries", return_value=(Path("/bin/ts"), Path("/bin/tsd"))),
            mock.patch.object(mvt, "find_mac_mirror_viewer", return_value=Path("/bin/mac-mirror-viewer.exe")),
            mock.patch.object(mvt, "ensure_tailscaled", return_value={"BackendState": "Running"}),
            mock.patch.object(mvt, "ensure_tailscale_connected", return_value={"BackendState": "Running"}),
            mock.patch.object(mvt, "launch_mac_mirror_viewer", side_effect=fake_launch),
        ):
            rc = mvt.cmd_connect(args)

        self.assertEqual(rc, 0)
        self.assertEqual(captured["video_ssh"], "test-mac")
        extra = captured["extra_args"]
        self.assertIn("--audio-port", extra)
        self.assertIn("5912", extra)
        self.assertIn("--no-speaker", extra)
        self.assertIn("--no-mic", extra)

    def test_driver_info_plist_metadata(self) -> None:
        plist_path = DRIVER_DIR / "Info.plist"
        self.assertTrue(plist_path.is_file())
        with plist_path.open("rb") as f:
            info = plistlib.load(f)
        self.assertEqual(info["CFBundleExecutable"], "MacMirrorAudio")
        self.assertEqual(info["CFBundleIdentifier"], "com.taeyoung.mac-mirror.audio.driver")
        self.assertTrue(info.get("AudioServerPlugIn_SandboxSafe", False))
        # Official kAudioServerPlugInTypeUUID
        plugin_types = info["CFPlugInTypes"]["443ABAB8-E7B3-491A-B985-BEB9187030DB"]
        self.assertEqual(len(plugin_types), 1)
        factory_uuid = plugin_types[0]
        self.assertEqual(info["CFPlugInFactories"][factory_uuid], "MacMirrorAudio_Create")

    @unittest.skipUnless(sys.platform == "darwin", "macOS-only CoreAudio driver & Swift helper tests")
    def test_macos_coreaudio_driver_build_and_exports(self) -> None:
        if not shutil.which("clang"):
            self.skipTest("clang not available")
        with tempfile.TemporaryDirectory() as tmp:
            out_bundle = Path(tmp) / "MacMirrorAudio.driver"
            res = subprocess.run(
                ["bash", str(DRIVER_DIR / "build.sh"), str(out_bundle)],
                capture_output=True,
                text=True,
                timeout=60,
                check=False,
            )
            self.assertEqual(res.returncode, 0, f"Driver build failed:\n{res.stdout}\n{res.stderr}")
            binary = out_bundle / "Contents" / "MacOS" / "MacMirrorAudio"
            self.assertTrue(binary.is_file())
            nm = subprocess.run(["nm", "-gU", str(binary)], capture_output=True, text=True, check=True)
            self.assertIn("_MacMirrorAudio_Create", nm.stdout)

    @unittest.skipUnless(sys.platform == "darwin", "macOS-only Swift helper audio test")
    def test_macos_helper_build_zero_warnings_and_audio_self_test(self) -> None:
        if not shutil.which("swiftc"):
            self.skipTest("swiftc not available")
        with tempfile.TemporaryDirectory() as tmp:
            out_bin = Path(tmp) / "mac-mirror-helper"
            build = subprocess.run(
                ["bash", str(HELPER_DIR / "build.sh"), str(out_bin)],
                capture_output=True,
                text=True,
                timeout=120,
                check=False,
            )
            self.assertEqual(build.returncode, 0, f"Helper build failed:\n{build.stdout}\n{build.stderr}")
            self.assertNotIn("warning:", build.stderr, f"Unexpected Swift warnings:\n{build.stderr}")

            st = subprocess.run(
                [str(out_bin), "--self-test-audio"],
                capture_output=True,
                text=True,
                timeout=30,
                check=False,
            )
            self.assertEqual(st.returncode, 0, f"Audio self-test failed:\n{st.stdout}\n{st.stderr}")
            self.assertIn("AudioSelfTest: PASSED", st.stdout)


if __name__ == "__main__":
    unittest.main()
