#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/../../.."
p=${CLOUDSDK_CORE_PROJECT:?}
name=${1:?}
src=tools/windows-ci/live
out=build/live/$name
mkdir -p "$out"
obj="$p-builds/$name/bench.exe"
hash=$(shasum -a 256 build/live/bench.exe | cut -d' ' -f1)
sed -e "s/__MODE__/${2:-neural}/" -e "s|__OBJECT__|$obj|" -e "s/__HASH__/$hash/" "$src/live.ps1" > "$out/start.ps1"
gcloud storage cp build/live/bench.exe "gs://$obj"
gcloud compute instances create "$name" --machine-type=g2-standard-4 --accelerator=type=nvidia-l4-vws,count=1 \
 --provisioning-model=SPOT --maintenance-policy=TERMINATE --image-project=windows-cloud --image-family=windows-2022 \
 --subnet=mirror-ci --no-address --tags=mirror-bench --boot-disk-auto-delete --boot-disk-type=pd-balanced \
 --service-account="mirror-reader@$p.iam.gserviceaccount.com" --scopes=storage-ro \
 --max-run-duration=20m --instance-termination-action=DELETE --no-restart-on-failure \
 --metadata=enable-guest-attributes=TRUE,block-project-ssh-keys=TRUE \
 --metadata-from-file="sysprep-specialize-script-ps1=$src/driver.ps1,windows-startup-script-ps1=$out/start.ps1" --quiet
