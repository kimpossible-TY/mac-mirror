"""Replay the same generated text and RFB inputs twice, with and without prior sessions."""
import contextlib
import csv
import json
import os
from pathlib import Path
import socket
import subprocess
import sys
import time

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / 'tools/windows-ci/live'))
import desktop
import fixture


class Focus:
    """The same opaque identity format as the foreground Mac probe."""
    def __init__(self):
        self.stdin = self.stdout = self

    def write(self, key):
        self.key = int(key)

    def flush(self):
        pass

    def readline(self):
        return json.dumps(dict(v=1, scroll_context=self.key, switch_window=self.key + 10,
                               switch_x=0, switch_y=0, switch_w=640, switch_h=400,
                               desktop_w=640, desktop_h=400, secure=False, ax_trusted=True))


def text_row(y, app):
    # Repeating baselines with distinct contents and opposite theme per app.
    ink, paper = (0xff101010, 0xffededed) if app else (0xffeeeeee, 0xff202020)
    bits = ((y // 14) * 2654435761) & 0xffffffff
    blocks = [ink if (bits >> (x % 24)) & 1 and 3 <= y % 14 <= 8 else paper for x in range(80)]
    return b''.join(x.to_bytes(4, 'little') * 8 for x in blocks)


def run(base, trained, docs):
    name = 'history' if trained else 'session'
    folder = base / name
    folder.mkdir(exist_ok=True)
    os.environ.pop("MIRROR_DESKTOP_PRIORS", None)
    if trained:
        # Generated history is independent of the scroll trace under test.
        labels = dict(switches=[0, 1] * 8 + [0],
                      wheels=[[app, -1, 48, 220] for app in (0, 1) for _ in range(8)])
        learned = subprocess.check_output([base / 'replay'], input=json.dumps(labels).encode())
        (folder / 'priors.json').write_bytes(learned)
        os.environ['MIRROR_DESKTOP_PRIORS'] = str(folder / 'priors.json')
    position = [128, 128]

    def send(message):
        command, identity, *args = message.split()
        app = int(identity)
        if command == 'focus':
            return app + 1
        if command == 'wheel':
            position[app] -= int(args[0]) * 2
        time.sleep(0.06)  # Make the helper metadata available before the image.
        top = position[app] * 2560
        return docs[app][top:top + fixture.SIZE]

    stats = folder / 'stats.txt'
    trace = folder / 'events.log'
    with socket.socket() as video, socket.socket() as metadata:
        for sock in (video, metadata):
            sock.bind(('127.0.0.1', 0))
            sock.listen()
            sock.settimeout(15)
        args = [base / 'local-test', str(video.getsockname()[1]), str(metadata.getsockname()[1]),
                str(int(trained))]
        with stats.open('w') as output, trace.open('w') as events, subprocess.Popen(args, stdout=output) as proc:
            try:
                with video.accept()[0] as conn, metadata.accept()[0] as meta:
                    conn.settimeout(20)
                    meta.settimeout(20)
                    stream, read = fixture.handshake(conn)
                    side = desktop.Metadata(meta)
                    side.thread.start()
                    try:
                        with contextlib.redirect_stdout(events):
                            desktop.serve(send, conn, stream, read, side, Focus())
                    finally:
                        side.stop.set()
                        side.thread.join(2)
                if proc.wait(timeout=10):
                    raise RuntimeError("Native test failed")
            finally:
                if proc.poll() is None:
                    proc.kill()

    lines = stats.read_text().splitlines()
    switches = list(csv.DictReader(lines[:18]))
    scrolls = [s.split() for s in lines[18:]]
    frames = [s.split() for s in trace.read_text().splitlines()]
    assert (len(switches), len(scrolls), len(frames)) == (17, 41, 58)
    for row, source in zip(switches, frames):
        assert row['crc32'] == source[6]
        assert row['off_errors'] == row['auto_errors'] == row['preview_errors'] == '0'
    for row, source in zip(scrolls, frames[17:]):
        assert row[3] == source[9]
        if row[0] != '21':
            # Sparse matching may abstain (dy == 0) on repeated lines. Use the
            # generator's exact displacement and full RGB overlap as the oracle.
            true_dy = 48 if source[4] == 'down' else -48
            assert float(row[1]) in (0, true_dy) and int(row[2]) in (0, true_dy)
            assert source[7] == '0'
    wheels = [r for r in scrolls if r[0] != '21']
    result = dict(switches=len(switches) - 1, hits=sum(r['actual'] == r['predicted'] for r in switches[1:]),
                  scrolls=len(wheels), predictions=sum(float(r[1]) != 0 for r in wheels),
                  verified_moves=sum(int(r[2]) != 0 for r in wheels),
                  tile_previews=sum(int(r[4]) > 0 for r in wheels))
    print(name, result, flush=True)
    return result, [s[6] for s in frames]


if __name__ == '__main__':
    if not __debug__:
        raise RuntimeError("Test requires Python assertions enabled")
    base = Path(sys.argv[1]).resolve()
    docs = [b''.join(text_row(i, app) for i in range(2200)) for app in (0, 1)]
    session, left = run(base, False, docs)
    history, right = run(base, True, docs)
    assert left == right
    assert history['hits'] == 15 and history['hits'] > session['hits']
    assert history['predictions'] >= 36 and history['predictions'] >= session['predictions']
    assert history['tile_previews'] >= 8
    (base / 'comparison.json').write_text(json.dumps(dict(session=session, history=history), indent=2) + '\n')
    print('PASS identical synthetic frames, CPU-only loopback. No GPU timings.')
