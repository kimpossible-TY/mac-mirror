#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/../.."
d=$(cat build/learning/last-test)
export MAC_MIRROR_LEARNING_HOME="$d/test-home"
"$1" test/learning/colab.py "$d"
"$d/learning-tests" "$d/cloud/Datasets-v1/candidate.mmmodel"
