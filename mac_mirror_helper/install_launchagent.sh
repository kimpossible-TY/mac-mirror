#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
SRC_FILE="${SCRIPT_DIR}/mac_mirror_helper.swift"
LABEL="com.taeyoung.mac-mirror-helper"
BIN_DIR="${HOME}/.local/bin"
INSTALL_BIN="${BIN_DIR}/mac-mirror-helper"
LOG_DIR="${HOME}/Library/Logs"
LOG_FILE="${LOG_DIR}/mac-mirror-helper.log"
PLIST_DIR="${HOME}/Library/LaunchAgents"
PLIST_PATH="${PLIST_DIR}/${LABEL}.plist"
UID_NUM="$(id -u)"

if [[ ! -f "${SRC_FILE}" ]]; then
    echo "Error: source file not found: ${SRC_FILE}" >&2
    exit 1
fi

mkdir -p "${BIN_DIR}" "${LOG_DIR}" "${PLIST_DIR}"

TMP_DIR="$(mktemp -d "${BIN_DIR}/.mac-mirror-helper-build.XXXXXX")"
TMP_BIN="${TMP_DIR}/mac-mirror-helper"
trap 'find "$TMP_DIR" -delete 2>/dev/null || true' EXIT

echo "Building ${SRC_FILE} -> ${INSTALL_BIN}..."
"${SCRIPT_DIR}/build.sh" "${TMP_BIN}"
chmod 755 "${TMP_BIN}"
mv -f "${TMP_BIN}" "${INSTALL_BIN}"
"${SCRIPT_DIR}/install_settings.sh" "${INSTALL_BIN}"

cat > "${PLIST_PATH}" <<EOF
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
    <key>Label</key>
    <string>${LABEL}</string>
    <key>ProgramArguments</key>
    <array>
        <string>${INSTALL_BIN}</string>
    </array>
    <key>RunAtLoad</key>
    <true/>
    <key>KeepAlive</key>
    <true/>
    <key>ProcessType</key>
    <string>Interactive</string>
    <key>StandardOutPath</key>
    <string>${LOG_FILE}</string>
    <key>StandardErrorPath</key>
    <string>${LOG_FILE}</string>
</dict>
</plist>
EOF
chmod 600 "${PLIST_PATH}"

launchctl bootout "gui/${UID_NUM}/${LABEL}" >/dev/null 2>&1 || true
launchctl bootstrap "gui/${UID_NUM}" "${PLIST_PATH}"
launchctl kickstart -k "gui/${UID_NUM}/${LABEL}"

echo "Installed and started ${LABEL} -> ${INSTALL_BIN}"
echo "Log file: ${LOG_FILE}"
