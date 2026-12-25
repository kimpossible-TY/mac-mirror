#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
OUT_BUNDLE="${1:-${SCRIPT_DIR}/build/MacMirrorAudio.driver}"
if [[ "${OUT_BUNDLE}" != /* ]]; then
    OUT_BUNDLE="${PWD}/${OUT_BUNDLE}"
fi

CONTENTS_DIR="${OUT_BUNDLE}/Contents"
MACOS_DIR="${CONTENTS_DIR}/MacOS"
BIN_PATH="${MACOS_DIR}/MacMirrorAudio"

mkdir -p "${MACOS_DIR}"
cp "${SCRIPT_DIR}/Info.plist" "${CONTENTS_DIR}/Info.plist"

ARCH_FLAGS=("-arch" "$(uname -m)")
if [[ "${UNIVERSAL:-0}" == "1" ]]; then
    ARCH_FLAGS=("-arch" "arm64" "-arch" "x86_64")
fi

clang -bundle -O2 -Wall -Wextra -Werror -std=c11 \
    "${ARCH_FLAGS[@]}" \
    -fvisibility=hidden \
    -framework CoreAudio \
    -framework CoreFoundation \
    "${SCRIPT_DIR}/MacMirrorAudio.c" \
    -o "${BIN_PATH}"

codesign --force --sign - --timestamp=none "${OUT_BUNDLE}"

echo "Built CoreAudio HAL driver: ${OUT_BUNDLE}"
