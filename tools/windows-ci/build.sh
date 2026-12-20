#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/../.."
for src in mac_mirror_viewer test/test_rfb_core; do
    dir="build/windows-ci/${src##*/}"
    cmake -S "$src" -B "$dir" -DCMAKE_BUILD_TYPE=Release \
        -DCMAKE_TOOLCHAIN_FILE="$PWD/mac_mirror_viewer/win_ui/mingw-w64-x86_64.cmake"
    cmake --build "$dir" --parallel 4
done
