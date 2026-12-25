#!/usr/bin/env bash
set -euo pipefail
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PLUGIN_HOME="${MAC_MIRROR_PLUGIN_HOME:-${HOME}/Library/Application Support/mac-mirror}"
DEST_DIR="${PLUGIN_HOME}/plugins/freefall"
ENABLE=0
for arg in "$@"; do
    case "$arg" in
        --enable) ENABLE=1 ;;
    esac
done

mkdir -p "${DEST_DIR}"
chmod 700 "${PLUGIN_HOME}" "${PLUGIN_HOME}/plugins" 2>/dev/null || true
"${SCRIPT_DIR}/build.sh" "${DEST_DIR}/freefall-plugin"
install -m 644 "${SCRIPT_DIR}/manifest.json" "${DEST_DIR}/manifest.json"
chmod 755 "${DEST_DIR}/freefall-plugin"
echo "Installed freefall plugin to ${DEST_DIR}"

if [[ "${ENABLE}" -eq 1 ]]; then
    HELPER_BIN="${HOME}/.local/bin/mac-mirror-helper"
    if [[ -x "${HELPER_BIN}" ]]; then
        "${HELPER_BIN}" --plugin-enable freefall
    else
        python3 - "${PLUGIN_HOME}/plugins-config.json" <<'PY'
import json, os, sys
from pathlib import Path
p = Path(sys.argv[1])
cfg = {"enabled": {}}
if p.is_file():
    cfg = json.loads(p.read_text("utf-8"))
cfg.setdefault("enabled", {})["freefall"] = True
p.write_text(json.dumps(cfg, indent=2, sort_keys=True) + "\n", "utf-8")
os.chmod(p, 0o600)
print(f"Enabled freefall in {p}")
PY
    fi
fi
