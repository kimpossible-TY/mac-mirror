"""Opt-in live Mac test. Run separately from the Windows desktop benchmark.

The installed login service is queried without a learning lease. A second
instance of the same executable learns in temporary folders on loopback.
"""
import contextlib
import json
import os
from pathlib import Path
import socket
import subprocess
import sys
import tempfile
import time

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools/windows-ci/live"))
import desktop

HELPER = Path.home() / ".local/bin/mac-mirror-helper"


def check(condition, message):
    if not condition:
        raise RuntimeError(message)


def ready(home, predicate):
    deadline = time.monotonic() + 16
    while time.monotonic() < deadline:
        target = home / "status.json"
        if target.exists():
            info = json.loads(target.read_bytes())
            if predicate(info):
                return info
        time.sleep(.1)
    raise TimeoutError("Incomplete login, recording or backup")


def send(sock, cmd, **kwargs):
    payload = json.dumps(dict(cmd=cmd, **kwargs), separators=(',', ':')).encode()
    sock.sendall(payload + b'\n')


def focus(stream, previous=0, needs_gain=False):
    deadline = time.monotonic() + 5
    while time.monotonic() < deadline:
        line = stream.readline()
        check(line, "helper disconnected")
        # Only inspect versioned geometry messages. Do not log their contents.
        if not line.startswith(b'{"v":1,'):
            continue
        metadata = json.loads(line)
        context = metadata.get('scroll_context')
        if (metadata.get("ax_trusted") and not metadata.get("secure") and metadata.get("switch_window")
            and context and context != previous and (not needs_gain or metadata.get("step_gain_milli"))):
            return context, metadata.get("step_gain_milli", 0), metadata.get("switch_prior", 0)
    raise TimeoutError("No safe foreground identity")


@contextlib.contextmanager
def isolated(home, env):
    with socket.socket() as tmp:
        tmp.bind(('127.0.0.1', 0))
        port = tmp.getsockname()[1]
    (home / 'status.json').unlink(missing_ok=True)
    proc = subprocess.Popen([HELPER, '--bind', '127.0.0.1', '--port', str(port)], env=env)
    try:
        ready(home, lambda s: s['trusted'] and s['backupCount'] and s['batches'])
        check(proc.poll() is None, "isolated helper stopped")
        with socket.create_connection(('127.0.0.1',port),timeout=6) as sock, sock.makefile('rb') as stream:
            yield sock,stream
    finally:
        proc.terminate()
        proc.wait(timeout=5)


def test(folder):
    home = folder/'home'
    local, remote = folder/'ssd', folder/'backup'
    env = dict(os.environ, MAC_MIRROR_LEARNING_HOME=str(home))
    check(HELPER.read_bytes() == (ROOT/'build/learning/mac-mirror-helper').read_bytes(), 'helper changed')
    subprocess.run([HELPER, '--learning-configure', local, remote], env=env,
                   stdout=subprocess.DEVNULL, check=True)
    with desktop.real_apps() as action:
        units = desktop.prime(action)
        first = action('focus 0')
        with socket.create_connection(('127.0.0.1',5901),timeout=6) as client, client.makefile('rb') as real:
            original, _, _ = focus(real)
            other = action('focus 1')
            alternate, _, _ = focus(real, original)
            check(original != alternate and first != other, 'login did not distinguish apps')
            check(action('focus 0') == first and focus(real, alternate)[0] == original, 'login identity changed')
            print('PASS login service provided two distinct stable foreground identities without a learning lease',flush=True)
        with isolated(home,env) as (sock,stream):
            previous = 0
            identities = {}
            for index in range(10):
                app = index % 2
                check(action(f'focus {app}') == (first,other)[app], 'app changed')
                ctx, _, _ = focus(stream, previous)
                check(identities.setdefault(app,ctx) == ctx, 'unstable test identity')
                previous = ctx
                send(sock,'learn_open')
                start = action(f'capture {app}')
                t = time.monotonic()
                end = action(f'wheel {app} -{units[app]}')
                elapsed = round((time.monotonic()-t)*1000)
                dy = desktop.displacement(start,end)
                check(dy==48 and 0<elapsed<=3000, 'unverified wheel displacement')
                send(sock, 'learn_wheel',ctx=ctx,source=0,units=-1,dy=dy,latency=elapsed)
                time.sleep(.2)
            send(sock,'learn_close')
            state = ready(home, lambda s: not s['connected'] and s['pending']==0
                          and s['transitions']==9 and s['wheels']==10 and s['batches']==s['backupCount'])
            check(not state['storageIssue'] and not state['backupIssue'], 'storage issue')
            for f in (local/'Learning-v1').glob('*.mmlearn'):
                check(f.read_bytes()==(remote/'Datasets-v1'/f.name).read_bytes(),'backup differs')
            print('PASS isolated live collection 9 switches and 10 verified scrolls, backup bytes matched',flush=True)
        action('focus 0')
        with isolated(home,env) as (sock,stream):
            send(sock,'learn_open')
            a, initial, target = focus(stream,needs_gain=True)
            check(initial==48000 and target==0,'cold start learned an unseen app')
            action('focus 1')
            b, gain, target = focus(stream,a,needs_gain=True)
            send(sock,'learn_close')
            check(a!=b and gain==48000 and target==a, 'reloaded priors failed')
            print('PASS restarted helper recalled both 48-pixel gains and the next app',flush=True)


if __name__ == '__main__':
    if sys.argv[1:] != ['--live'] or Path.cwd()!=ROOT:
        raise SystemExit('Run python3 test/learning/desktop_helper.py --live from the repository root')
    with tempfile.TemporaryDirectory(dir=ROOT/'build/learning') as tmp:
        test(Path(tmp))
