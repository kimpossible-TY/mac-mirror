#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/../.."
export CLOUDSDK_CORE_PROJECT="${1:?provide dedicated project id}"
p=$CLOUDSDK_CORE_PROJECT
zone=asia-northeast3-a
bucket="$p-builds"
name="mirror-$(openssl rand -hex 6)"
bash tools/windows-ci/build.sh
base=build/windows-ci
viewer=$base/mac_mirror_viewer/mac-mirror-viewer.exe
core=$base/test_rfb_core/test_rfb_core.exe
out="$base/$name"
mkdir "$out"
echo "Run $name in $p, results in $out"
hash_file() { shasum -a 256 "$1" | cut -d' ' -f1; }
shasum -a 256 "$viewer" "$core" > "$out/SHA256SUMS"
sed -e "s/__VIEWER__/$(hash_file "$viewer")/g" -e "s/__CORE__/$(hash_file "$core")/g" \
    -e "s/__BUCKET__/$bucket/g" -e "s/__RUN__/$name/g" tools/windows-ci/guest.ps1 > "$out/start.ps1"
instances() { gcloud compute instances "$@" --zone="$zone" --quiet; }
created=false
cleanup() {
    if $created; then
        instances delete "$name" --delete-disks=all || echo "Check VM cleanup for $name" >&2
    fi
    gcloud storage rm "gs://$bucket/$name/*" || echo "Check upload cleanup for $name" >&2
}
trap cleanup EXIT
gcloud storage cp "$viewer" "$core" "gs://$bucket/$name/"
instances create "$name" --machine-type=e2-standard-4 --image-project=windows-cloud \
    --image-family=windows-2022 --subnet=mirror-ci --no-address --boot-disk-auto-delete \
    --service-account="mirror-reader@$p.iam.gserviceaccount.com" --scopes=storage-ro \
    --provisioning-model=SPOT --maintenance-policy=TERMINATE \
    --max-run-duration=15m --instance-termination-action=DELETE --no-restart-on-failure \
    --metadata=enable-guest-attributes=TRUE,block-project-ssh-keys=TRUE \
    --metadata-from-file="sysprep-specialize-script-ps1=$out/start.ps1"
created=true
deadline=$((SECONDS + 720))
until (( SECONDS >= deadline )); do
    sleep 15
    if instances get-guest-attributes "$name" --query-path=mirror/result --format=json > "$out/attributes.json" 2>>"$out/poll.log" &&
       jq -e 'first(.. | objects | select(.key=="result") | .value | fromjson)' "$out/attributes.json" > "$out/result.json"; then
        cat "$out/result.json"
        jq -e '.passed == true and .viewerExit == 0 and .coreExit == 0' "$out/result.json" >/dev/null
        exit 0
    fi
done
echo "Incomplete Windows test: timed out waiting for a result (Spot reclaim is possible; check VM events)" >&2
exit 1
