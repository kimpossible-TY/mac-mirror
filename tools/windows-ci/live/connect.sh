#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/../../.."
name=${1:?}
out=build/live/$name
src=tools/windows-ci/live
mode=${2:-neural}
bridge=fixture.py
case "$mode" in
    desktop) checker=desktop_check.py; bridge=desktop.py ;;
    switch) checker=switch_check.py ;;
    scroll) checker=scroll_check.py ;;
    neural) checker=check.py ;;
    *) echo 'Expected neural, scroll, switch or desktop' >&2; exit 2 ;;
esac
fetch() {
    gcloud compute instances get-guest-attributes "$name" --query-path=bench/ --format=json > "$out/attrs.json" 2>>"$out/poll.log" || return 1
    jq -e 'map({key:.key,value:.value})|from_entries' "$out/attrs.json" > "$out/status.json"
}
wait_for() {
    local deadline=$((SECONDS+$2))
    while ((SECONDS<deadline)); do
        if fetch; then
            if jq -e '.error // empty' "$out/status.json" >&2; then return 1; fi
            if jq -e -r ".$1" "$out/status.json" > "$out/$1"; then return 0; fi
        fi
        sleep 10
    done
    echo "Timeout waiting for $1" >&2
    return 1
}
wait_for ready 810
jq -r .gpu "$out/status.json" | tee "$out/gpu.txt"
PYTHONUNBUFFERED=1 gcloud compute start-iap-tunnel "$name" 45900 --local-host-port=127.0.0.1:0 --iap-tunnel-disable-connection-check > "$out/tunnel.log" 2>&1 &
tunnel=$!
trap 'kill "$tunnel" 2>/dev/null || true' EXIT
for i in {1..25}; do
    port=$(sed -nE 's/.*Listening on port [^0-9]*([0-9]+).*/\1/p' "$out/tunnel.log" | head -1)
    if [[ -n "$port" ]]; then break; fi
    sleep 1
done
[[ -n "$port" ]] || { cat "$out/tunnel.log"; exit 1; }
python3 "$src/$bridge" "$port" "$mode" | tee "$out/events.log" || { fetch && cat "$out/status.json"; exit 1; }
wait_for csv 70
tr -d '\r' < "$out/csv" > "$out/stats.csv"
python3 "$src/$checker" "$out" | tee "$out/summary.json"
