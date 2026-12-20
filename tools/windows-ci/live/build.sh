#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/../../.."
case "${1:-neural}" in
    desktop) mode=-DMIRROR_DESKTOP ;;
    switch) mode=-DMIRROR_SWITCH_AB ;;
    scroll) mode=-DMIRROR_SCROLL_AB ;;
    neural) mode=-DMIRROR_NEURAL ;;
    *) echo 'Expected neural, scroll, switch or desktop' >&2; exit 2 ;;
esac
mkdir -p build/live
cmake -S mac_mirror_viewer -B build/live/viewer -DCMAKE_BUILD_TYPE=Release
cmake --build build/live/viewer --target rfb_core --parallel 4
x86_64-w64-mingw32-g++ "$mode" -std=c++17 -O2 -static -DNOMINMAX -DWIN32_LEAN_AND_MEAN -DUNICODE -D_UNICODE \
    -Imac_mirror_viewer/{win_ui,include,core_client} tools/windows-ci/live/bench.cpp \
    mac_mirror_viewer/win_ui/d3d_frame_interpolator.cpp build/live/viewer/librfb_core.a \
    -ld3d11 -ldxgi -ld2d1 -ldwrite -luuid -lws2_32 -lbcrypt -lole32 -lwinmm -o build/live/bench.exe
