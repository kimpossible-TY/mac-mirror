#!/usr/bin/env bash
set -euo pipefail

DEST_BUNDLE="/Library/Audio/Plug-Ins/HAL/MacMirrorAudio.driver"

if [[ -d "${DEST_BUNDLE}" ]]; then
    echo "Removing ${DEST_BUNDLE}..."
    sudo find "${DEST_BUNDLE}" -delete
    sudo killall -9 coreaudiod || true
    echo "Removed MacMirrorAudio.driver and restarted coreaudiod."
else
    echo "MacMirrorAudio.driver is not installed."
fi
