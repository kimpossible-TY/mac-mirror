#!/usr/bin/env bash
set -euo pipefail
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
target="${1:-${SCRIPT_DIR}/freefall-plugin}"
if [[ "$target" != /* ]]; then target="$PWD/$target"; fi
mkdir -p "$(dirname "$target")"
swiftc -O "${SCRIPT_DIR}/FreefallPlugin.swift" -o "$target"
chmod 755 "$target"
