#!/usr/bin/env bash
set -euo pipefail
bin="$1"
app="$HOME/Applications/Mac Mirror.app"
here="$(cd "$(dirname "$0")" && pwd)"
contents="$app/Contents"
mkdir -p "$contents/MacOS" "$contents/Resources"
install -m 644 "$here/../assets/MacMirror.icns" "$contents/Resources/MacMirror.icns"
install -m 755 "$here/send-video.sh" "$contents/Resources/send-video.sh"
install -m 755 "$bin" "$contents/MacOS/mac-mirror-settings"
cat > "$contents/Info.plist" <<'PLIST'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
  <key>CFBundleIdentifier</key><string>com.taeyoung.mac-mirror.settings</string>
  <key>CFBundleExecutable</key><string>mac-mirror-settings</string>
  <key>CFBundleName</key><string>Mac Mirror</string>
  <key>CFBundleIconFile</key><string>MacMirror</string>
  <key>NSScreenCaptureUsageDescription</key><string>Send the main display to your Mac Mirror viewer over SSH.</string>
  <key>CFBundleVersion</key><string>1</string>
  <key>CFBundleShortVersionString</key><string>1.0</string>
  <key>CFBundlePackageType</key><string>APPL</string>
  <key>NSHighResolutionCapable</key><true/>
</dict>
</plist>
PLIST
codesign --force -s - "$app"
codesign --verify --strict "$app"
