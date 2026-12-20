"""Test policy gates without an actual cloud project, GPU, screen or personal key."""
import json
from pathlib import Path
import runpy
import sys
import unittest
from unittest.mock import patch


ROOT = Path(__file__).resolve().parents[1]
policy = runpy.run_path(str(ROOT / "tools/windows-ci/live/desktop_check.py"))["choose_policy"]
launcher = runpy.run_path(str(ROOT / "tools/learning/package.py"))["launcher"]
bridge = ROOT / "tools/windows-ci/live"
with patch.object(sys, "path", [str(bridge), *sys.path]):
    desktop = runpy.run_path(str(bridge / "desktop.py"))


class LearningPolicyTests(unittest.TestCase):
    def setUp(self):
        self.run = dict(
            switch=dict(hits=15, predictions=15, stale=0, expired=0, early_exact=15,
                        exact_ms=dict(paired_saved=dict(median=10))),
            scroll=dict(early=38, first_ms=dict(missing=0, paired_saved=dict(median=10)),
                        settle_ms=dict(paired_saved=dict(median=2))),
            history=dict(incorrect_scroll=0), final_readbacks=112, final_errors=0)

    def test_windows_launcher_with_and_without_prediction(self):
        self.assertEqual(policy(self.run), dict(predictive_switch="auto", predictive_scroll="auto"))
        self.assertIn(b"--predictive-switch auto --predictive-scroll off", launcher("auto", "off"))
        with self.assertRaises(ValueError):
            launcher("invalid", "auto")

    def test_never_package_invalid_pixels(self):
        for key, bad in (("final_readbacks", 111), ("final_errors", 1)):
            with self.subTest(key=key), self.assertRaises(ValueError):
                policy({**self.run, key: bad})

    def test_switch_regressions_leave_scroll_enabled(self):
        for key, bad in (("hits", 14), ("stale", 1), ("expired", 1), ("early_exact", 7),
                         ("exact_ms", {"paired_saved": {"median": 0}})):
            switches = {**self.run["switch"], key: bad}
            with self.subTest(key=key):
                self.assertEqual(policy({**self.run, "switch": switches}),
                                 dict(predictive_switch="off", predictive_scroll="auto"))

    def test_scroll_correctness_and_settle_gate(self):
        for field, change in (("history", {"incorrect_scroll": 1}), ("scroll", {"early": 19}),
                              ("scroll", {"first_ms": {"missing": 1}}),
                              ("scroll", {"settle_ms": {"paired_saved": {"median": -8.01}}})):
            entry = {**self.run[field], **change}
            with self.subTest(change=change):
                self.assertEqual(policy({**self.run, field: entry}),
                                 dict(predictive_switch="auto", predictive_scroll="off"))

    def test_live_calibration_matches_each_app_and_rejects_ambiguity(self):
        rows = b''.join(bytes([0, y % 251, y // 251, 0]) * 640 for y in range(600))
        pos = [0, 0]

        def send(message):
            cmd, name, *args = message.split()
            app = int(name)
            if cmd == "focus":
                return app + 1
            if cmd == "wheel":
                pos[app] -= int(args[0]) * (app + 1)
            return rows[pos[app]*2560:(pos[app]+400)*2560]

        with patch("time.sleep"):
            self.assertEqual(desktop["prime"](send), [48, 24])
        before = send("capture 0")
        self.assertEqual(desktop["displacement"](before, before), 0)
        corrupt = bytearray(send("wheel 0 -48"))
        corrupt[211] ^= 255  # Ignore only the fourth byte of an opaque pixel.
        self.assertEqual(desktop["displacement"](before, corrupt), 48)
        corrupt[8100] ^= 1
        self.assertEqual(desktop["displacement"](before, corrupt), 0)
        with self.assertRaises(ValueError):
            desktop["displacement"](before, b'')

    def test_calibrated_policy_rejects_inexact_overlaps(self):
        self.run.update(calibration=dict(target_px=48, wheel_units=[24,48]), exact_overlap=39)
        self.run["scroll"]["n"] = 40
        self.assertEqual(policy(self.run)["predictive_scroll"], "off")
        self.run["exact_overlap"] = 40
        self.assertEqual(policy(self.run)["predictive_scroll"], "auto")

    def test_notebook_has_no_outputs_and_matches_trainer(self):
        path = ROOT / "tools/learning"
        doc = json.loads((path / "mac-mirror-Colab.ipynb").read_text(encoding="utf-8"))
        source = (path / "train.py").read_text(encoding="utf-8").split('\nif __name__ == "__main__":')[0]
        cells = [c for c in doc["cells"] if c["cell_type"] == "code"]
        self.assertIn(source, ["".join(c["source"]) for c in cells])
        for cell in cells:
            self.assertEqual(cell["outputs"], [])
            compile("".join(cell["source"]), "mac-mirror-Colab.ipynb", "exec")
