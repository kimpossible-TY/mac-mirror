#!/usr/bin/env bash
set -euo pipefail
target="${1:-$PWD/mac-mirror-helper}"
if [[ "$target" != /* ]]; then target="$PWD/$target"; fi
cd "$(dirname "$0")"
dir=$(mktemp -d)
trap 'rm -f "$dir/main.swift"; rmdir "$dir"' EXIT
cp mac_mirror_helper.swift "$dir/main.swift"
swiftc -O -D MIRROR_LEARNING "$dir/main.swift" AudioBridge.swift LearningStore.swift Personalization.swift LearningRuntime.swift PluginStore.swift PluginBroker.swift Settings.swift -o "$target"
