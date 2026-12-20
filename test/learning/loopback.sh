#!/usr/bin/env bash
# CPU-only structural check of the RFB bridge and history replay. macOS, no GUI.
set -euo pipefail
cd "$(dirname "$0")/../.."
dir=build/learning/loopback
mkdir -p "$dir"
swiftc -O mac_mirror_helper/{LearningStore,Personalization}.swift tools/windows-ci/live/Replay.swift -o "$dir/replay"
cc -O2 -c mac_mirror_viewer/core_client/miniz.c -o "$dir/miniz.o"
c++ -O2 -std=c++17 -Imac_mirror_viewer/{win_ui,include,core_client} -Itools/windows-ci/live \
    test/learning/loopback.cpp mac_mirror_viewer/core_client/*.cpp "$dir/miniz.o" -o "$dir/local-test"
python3 test/learning/loopback.py "$dir"
