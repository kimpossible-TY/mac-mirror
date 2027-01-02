#!/usr/bin/env bash
set -euo pipefail
target="${1:-$PWD/mac-mirror-helper}"
if [[ "$target" != /* ]]; then target="$PWD/$target"; fi
cd "$(dirname "$0")"
dir=$(mktemp -d)
trap 'find "$dir" -delete' EXIT
cp mac_mirror_helper.swift "$dir/main.swift"

sdk_args=()
clang_sdk_args=()
# CommandLineTools macOS 27 SDK references SwiftUIMacros which is absent in CLT-only setups;
# prefer MacOSX26 SDK when present and SwiftUIMacros plugin is missing.
if [[ -d "/Library/Developer/CommandLineTools/SDKs/MacOSX26.5.sdk" ]] && \
   [[ ! -e "/Library/Developer/CommandLineTools/usr/lib/swift/host/plugins/libSwiftUIMacros.dylib" ]]; then
    sdk_args=(-sdk /Library/Developer/CommandLineTools/SDKs/MacOSX26.5.sdk)
    clang_sdk_args=(-isysroot /Library/Developer/CommandLineTools/SDKs/MacOSX26.5.sdk)
fi

clang "${clang_sdk_args[@]}" -fobjc-arc -O2 -c VirtualDisplayBridge.m -o "$dir/VirtualDisplayBridge.o"
swiftc "${sdk_args[@]}" -O -D MIRROR_LEARNING -import-objc-header VirtualDisplayBridge.h \
    "$dir/main.swift" AudioBridge.swift LearningStore.swift Personalization.swift \
    LearningRuntime.swift PluginStore.swift PluginBroker.swift Settings.swift \
    VirtualDisplayManager.swift VideoSender.swift "$dir/VirtualDisplayBridge.o" -o "$target"
