#!/bin/bash
set -euo pipefail
cd "$(dirname "$0")"
home="$HOME/Library/Application Support/mac-mirror"
label=com.taeyoung.mac-mirror-trainer
plist="$HOME/Library/LaunchAgents/$label.plist"
domain="gui/$(id -u)"
if [[ ${1:-} == --remove ]]; then
    launchctl bootout "$domain/$label" 2>/dev/null || true
    rm -f "$plist"
    exit 0
fi
umask 077
backend=cpu
if [[ -f "$home/trainer/backend" ]]; then backend=$(cat "$home/trainer/backend"); fi
if [[ $# == 2 && $1 == --backend ]]; then
    backend=$2
elif [[ $# != 0 ]]; then
    echo "Usage: $0 [--backend cpu|mps|mlx] [or --remove]" >&2
    exit 2
fi
packages=(torch==2.16.0 cryptography==51.0.1 numpy==2.5.5)
case "$backend" in
    mlx) packages+=(mlx==0.33.0 mlx-metal==0.33.0) ;;
    cpu|mps) ;;
    *) echo "Unknown training backend" >&2; exit 2 ;;
esac
root=$(plutil -extract root raw "$home/settings.json")
test -f "$root/Learning-v1/store.id" || { echo "Connect the configured learning volume first."; exit 1; }
runtime="$root/.trainer/venv"
mkdir -p "$home/trainer" "$HOME/Library/LaunchAgents"
if [[ ! -x "$runtime/bin/python" ]]; then uv venv --python 3.13 "$runtime"; fi
uv pip install --python "$runtime/bin/python" "${packages[@]}"
"$runtime/bin/python" -I -c 'import torch, cryptography, numpy'
if [[ $backend == mlx ]]; then
    "$runtime/bin/python" -I -c 'import mlx.core as mx; mx.set_default_device(mx.gpu); mx.eval(mx.arange(8)*2)'
elif [[ $backend == mps ]]; then
    "$runtime/bin/python" -I -c 'import torch; torch.ones(8,device="mps"); torch.mps.synchronize()'
fi
install -m 600 train.py mlx_backend.py autolearn.py "$home/trainer/"
printf '%s\n' "$backend" >"$home/trainer/backend.new"
mv -f "$home/trainer/backend.new" "$home/trainer/backend"
"$runtime/bin/python" -I - "$plist" "$label" "$runtime/bin/python" "$home/trainer/autolearn.py" <<'PY'
import plistlib, sys
path,label,python,script=sys.argv[1:]
with open(path,'wb') as f:
    plistlib.dump(dict(Label=label,ProgramArguments=[python,'-I','-B',script],
        RunAtLoad=True,StartInterval=300,ProcessType='Background',Nice=15,
        LowPriorityIO=True), f)
PY
plutil -lint "$plist"
launchctl bootout "$domain/$label" 2>/dev/null || true
launchctl bootstrap "$domain" "$plist"
