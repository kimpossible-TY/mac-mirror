#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/../../.."
src=tools/windows-ci/live
prior="${1:?use an earlier desktop result directory}"
out="${2:?output directory}"
mkdir -p "$out"
swiftc -O mac_mirror_helper/{LearningStore,Personalization}.swift "$src/Replay.swift" -o "$out/replay"
python3 "$src/prepare_history.py" "$prior" > "$out/prior-events.json"
"$out/replay" < "$out/prior-events.json" > "$out/priors.json"
shasum -a 256 "$prior"/{events.log,stats.csv,gpu.txt} "$out"/{prior-events.json,priors.json} \
    "$src"/{prepare_history.py,prepare_history.sh,Replay.swift} mac_mirror_helper/{LearningStore,Personalization}.swift > "$out/history.sha256"
