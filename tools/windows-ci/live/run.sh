#!/usr/bin/env bash
# Runs temporary test applications in the foreground once the GPU is ready.
set -euo pipefail
cd "$(dirname "$0")/../../.."
export CLOUDSDK_CORE_PROJECT="${1:?dedicated project required}"
export CLOUDSDK_COMPUTE_ZONE=asia-northeast3-a
src=tools/windows-ci/live
mode=${2:-neural}
if [[ "$mode" == desktop ]]; then
    unset MIRROR_DESKTOP_PRIORS
    # Check the session before allocating a billable GPU. The bridge also
    # checks the foreground app and security state for every action.
    swift -e 'import AppKit
        guard let session = CGSessionCopyCurrentDictionary() as? [String:Any],
              session["CGSSessionScreenIsLocked"] as? Bool != true,
              session[kCGSessionOnConsoleKey as String] as? Bool == true else {
            fputs("Unlock the Mac before starting the desktop test.\n",stderr)
            exit(1)
        }
        guard AXIsProcessTrusted(), CGPreflightScreenCaptureAccess() else {
            fputs("Desktop test requires Accessibility and Screen Recording.\n",stderr)
            exit(1)
        }'
    for required in "/Applications/Google Chrome.app/Contents/MacOS/Google Chrome" \
                    /opt/homebrew/share/doc/git-doc/{MyFirstContribution.html,git.adoc}; do
        [[ -r "$required" ]] || { echo "Missing desktop test prerequisite: $required" >&2; exit 1; }
    done
fi
name=mirror-l4-$(openssl rand -hex 5)
echo "Run $name ($mode), artifacts in build/live/$name"
quota=$(gcloud compute project-info describe --format=json | jq -e '.quotas[]|select(.metric=="GPUS_ALL_REGIONS")|.limit-.usage')
jq -en --argjson free "$quota" '$free>=1' >/dev/null || { echo 'GPU quota unavailable' >&2; exit 1; }
bash "$src/build.sh" "$mode"
if [[ "$mode" == desktop ]]; then
    if [[ -n "${3:-}" ]]; then
        bash "$src/prepare_history.sh" "$3" "$PWD/build/live/$name"
        export MIRROR_DESKTOP_PRIORS="$PWD/build/live/$name/priors.json"
    fi
    swiftc -O "$src/Desktop.swift" -o build/live/Desktop
    export MIRROR_DESKTOP_CALIBRATION="$PWD/build/live/$name/calibration.json"
else
    swiftc -O "$src/Reader.swift" -o build/live/Reader
fi
if [[ "$mode" == switch || "$mode" == desktop ]]; then
    swiftc -D MIRROR_FOCUS_PROBE mac_mirror_helper/mac_mirror_helper.swift -o build/live/FocusProbe
fi
cleanup() {
    local rc=$?
    if ! gcloud compute instances delete "$name" --delete-disks=all --quiet; then
        echo "Verify VM deletion: $name" >&2
        rc=1
    fi
    gcloud storage rm "gs://$CLOUDSDK_CORE_PROJECT-builds/$name/bench.exe" || rc=1
    exit "$rc"
}
trap cleanup EXIT
bash "$src/provision.sh" "$name" "$mode"
if [[ "$mode" == desktop ]]; then
    shasum -a 256 build/live/{bench.exe,Desktop,FocusProbe} "$src"/{Desktop.swift,desktop.py,desktop_check.py,fixture.py,switch_fixture.py,scroll_bench.h,switch_bench.h,bench.cpp} mac_mirror_viewer/win_ui/{app_switch.h,app_switch_compositor.h,predictive_scroll.h,scroll_compositor.h} > "build/live/$name/SHA256SUMS"
    shasum -a 256 mac_mirror_viewer/win_ui/document_tiles.h mac_mirror_viewer/core_client/{rfb_session,text_helper_client}.cpp >> "build/live/$name/SHA256SUMS"
    if [[ -f "build/live/$name/history.sha256" ]]; then
        cat "build/live/$name/history.sha256" >> "build/live/$name/SHA256SUMS"
    fi
else
    shasum -a 256 build/live/{bench.exe,Reader} "$src/fixture.py" > "build/live/$name/SHA256SUMS"
fi
if [[ "$mode" == switch ]]; then
    shasum -a 256 build/live/FocusProbe "$src"/switch_{fixture.py,bench.h,check.py} \
        mac_mirror_viewer/win_ui/app_switch*.h >> "build/live/$name/SHA256SUMS"
fi
bash "$src/connect.sh" "$name" "$mode"
if [[ "$mode" == desktop ]]; then
    shasum -a 256 "build/live/$name"/{calibration.json,events.log,stats.csv,gpu.txt,summary.json} >> "build/live/$name/SHA256SUMS"
fi
