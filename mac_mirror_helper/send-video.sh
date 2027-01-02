#!/bin/bash
set -eu
umask 077
dir=$(mktemp -d /tmp/mac-mirror.XXXXXXXX)
trap 'rm -f "$dir/video"; rmdir "$dir"' EXIT
mkfifo "$dir/video"
open -n "$HOME/Applications/Mac Mirror.app" --args --send-video "$dir/video"
cat "$dir/video"
