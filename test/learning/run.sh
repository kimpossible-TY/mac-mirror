#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/../.."
mkdir -p build/learning
case_dir=$(mktemp -d "$PWD/build/learning/test.XXXXXX")
export MAC_MIRROR_LEARNING_HOME="$case_dir/test-home"
swiftc -D MIRROR_LEARNING_TEST mac_mirror_helper/{LearningStore,Personalization,LearningRuntime}.swift test/learning/main.swift -o "$case_dir/learning-tests"
"$case_dir/learning-tests"
MAC_MIRROR_LEARNING_HOME="$case_dir/fresh/test-home" "$case_dir/learning-tests" --recovery
printf '%s\n' "$case_dir" > build/learning/last-test
