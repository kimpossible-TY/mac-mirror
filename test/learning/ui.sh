#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/../.."
mkdir -p build/learning
dir=$(mktemp -d "$PWD/build/learning/ui.XXXXXX")
export MAC_MIRROR_LEARNING_HOME="$dir/test-home"
echo "$dir" >build/learning/last-ui
swiftc -O mac_mirror_helper/{LearningStore,PluginStore,Settings}.swift test/learning/ui/main.swift -o "$dir/settings-test"
for phase in save verify panels; do
    python3 - "$dir" "$phase" <<'PY'
import subprocess
import sys
d, phase = sys.argv[1:]
subprocess.run([d + '/settings-test', '--settings', d, phase], check=True, timeout=25)
PY
done
