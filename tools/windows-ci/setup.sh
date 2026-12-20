#!/usr/bin/env bash
# One-time setup in a dedicated, billing-enabled GCP project.
set -euo pipefail
export CLOUDSDK_CORE_PROJECT="${1:?provide project id}"
p=$CLOUDSDK_CORE_PROJECT
bucket="gs://$p-builds"
gcloud services enable compute.googleapis.com storage.googleapis.com iam.googleapis.com
gcloud compute networks create mirror-ci --subnet-mode=custom
gcloud compute networks subnets create mirror-ci --network=mirror-ci --region=asia-northeast3 --range=10.93.0.0/24 --enable-private-ip-google-access
gcloud iam service-accounts create mirror-reader
gcloud storage buckets create "$bucket" --location=asia-northeast3 --uniform-bucket-level-access --public-access-prevention --soft-delete-duration=0s
gcloud storage buckets update "$bucket" --lifecycle-file="$(dirname "$0")/lifecycle.json"
gcloud storage buckets add-iam-policy-binding "$bucket" --member="serviceAccount:mirror-reader@$p.iam.gserviceaccount.com" --role=roles/storage.objectViewer
# Optional L4 test path. Only tagged VMs accept the IAP tunnel.
gcloud services enable iap.googleapis.com
gcloud compute firewall-rules create mirror-iap --network=mirror-ci --source-ranges=35.235.240.0/20 --allow=tcp:45900 --target-tags=mirror-bench
