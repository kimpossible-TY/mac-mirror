"""Convert an earlier, independently checked workload into anonymized training labels."""
import json
from pathlib import Path
import sys

import desktop_check


def extract(folder):
    desktop_check.analyze(folder)
    events = [line.split() for line in (folder / "events.log").read_text().splitlines()]
    rows = desktop_check.read((folder / "stats.csv").read_text().splitlines()[18:])
    wheels = []
    for event, result in zip(events[17:], rows):
        dy = result["dy"]
        if result["action"] != "scroll" or not dy:
            continue
        units = 1 if event[4] == "up" else -1
        latency = round(result["rfb_ms"])
        if dy * units < 0 and 0 < latency <= 1400:
            wheels.append([int(event[1]), units, dy, latency])
    return dict(switches=[int(event[1]) for event in events[:17]], wheels=wheels)


if __name__ == "__main__":
    print(json.dumps(extract(Path(sys.argv[1]))))
