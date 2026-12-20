"""Exercise the exact notebook training cell, including its refusal to promote ties."""
import json
from pathlib import Path
import sys
from tempfile import TemporaryDirectory
from cryptography.exceptions import InvalidTag

root = Path(__file__).resolve().parents[2]
case = Path(sys.argv[1])
folder = case / "cloud" / "Datasets-v1"
key = (case / "test-home" / "learning.key").read_bytes()
notebook = json.loads((root / "tools/learning/mac-mirror-Colab.ipynb").read_text())
ns = {}
for cell in notebook["cells"]:
    if cell["cell_type"] != "code":
        continue
    source = "".join(cell["source"])
    code = compile(source, "notebook", "exec")
    if "def run_training(" in source:
        assert source == (root / "tools/learning/train.py").read_text().split('\nif __name__ == "__main__":')[0]
        exec(code, ns)
with TemporaryDirectory() as tmp:
    output = Path(tmp) / "candidate.mmmodel"
    events = ns["load_events"](folder, key)
    assert len(events) == 639
    # Score before updating. The fourth observation, never the third, may use
    # a new context. A stale neural rule falls back to those same online votes.
    h, y = ("a"*16,), "b"*16
    changed = [(h, y)] * 16
    online = ns["online_guesses"]([], changed)
    assert online == [None] * 3 + [y] * 13
    assert ns["evaluate"](changed, {h: {"next": "c"*16}}, online) == (4, 12, True)
    assert ns["evaluate"](changed, {}, online) == (13, 0, False)
    print("PASS chronological online comparison and 12-prediction rollback")
    assert ns["train"](events[:199], key, output)["status"] == "collecting"
    assert not output.exists()
    ab = [(("0"*16,), "1"*16), (("1"*16,), "0"*16)] * 150
    assert ns["train"](ab, key, output)["status"] == "keep_online"
    assert not output.exists()
    copy = Path(tmp) / "store.id"
    copy.write_bytes((folder / "store.id").read_bytes())
    original = next(folder.glob("*.mmlearn"))
    (Path(tmp) / original.name).write_bytes(original.read_bytes()[:-1] + bytes([original.read_bytes()[-1] ^ 1]))
    try:
        ns["load_events"](tmp, key)
    except InvalidTag:
        pass
    else:
        raise AssertionError("accepted tampered file")
    print("PASS notebook matches trainer, collecting and tie gates, corruption rejected")
    result = ns["run_training"](folder, key)
    print(json.dumps(result, indent=2))
    assert result["status"] == "candidate_saved" and result["correct"] > result["baseline"]
