#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
BUILD_BUNDLE="${SCRIPT_DIR}/build/MacMirrorAudio.driver"
DEST_DIR="/Library/Audio/Plug-Ins/HAL"
DEST_BUNDLE="${DEST_DIR}/MacMirrorAudio.driver"

bash "${SCRIPT_DIR}/build.sh" "${BUILD_BUNDLE}"

echo "Installing ${DEST_BUNDLE} (requires administrator password once)..."
sudo mkdir -p "${DEST_DIR}"
if [[ -d "${DEST_BUNDLE}" ]]; then
    sudo find "${DEST_BUNDLE}" -delete
fi
sudo cp -R "${BUILD_BUNDLE}" "${DEST_BUNDLE}"
sudo chown -R root:wheel "${DEST_BUNDLE}"
sudo chmod -R go-w "${DEST_BUNDLE}"

echo "Restarting coreaudiod so macOS loads Mac Mirror Microphone & Mac Mirror Speaker..."
sudo killall -9 coreaudiod || true
sleep 1

echo "Done! 'Mac Mirror Microphone' and 'Mac Mirror Speaker' are now available in System Settings -> Sound."
