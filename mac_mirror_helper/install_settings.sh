#!/usr/bin/env bash
set -euo pipefail
bin="$1"
app="$HOME/Applications/mac-mirror 설정.app"
contents="$app/Contents"
mkdir -p "$contents/MacOS"
install -m 755 "$bin" "$contents/MacOS/mac-mirror-settings"
cat > "$contents/Info.plist" <<'PLIST'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
  <key>CFBundleIdentifier</key><string>com.taeyoung.mac-mirror.settings</string>
  <key>CFBundleExecutable</key><string>mac-mirror-settings</string>
  <key>CFBundleName</key><string>mac-mirror 설정</string>
  <key>CFBundleVersion</key><string>1</string>
  <key>CFBundleShortVersionString</key><string>1.0</string>
  <key>CFBundlePackageType</key><string>APPL</string>
  <key>NSHighResolutionCapable</key><true/>
</dict>
</plist>
PLIST
codesign --force -s - "$app"
codesign --verify --strict "$app"
