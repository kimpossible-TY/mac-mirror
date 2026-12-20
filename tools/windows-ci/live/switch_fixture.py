"""Only forward test-reader pixels and anonymous, foreground-checked window metadata."""
import json
import struct
import subprocess
import threading
import time
import zlib


class Metadata:
    """Repeat the last verified sample at the helper's one-second heartbeat."""
    def __init__(self, sock):
        self.sock = sock
        self.lock = threading.Lock()
        self.stop = threading.Event()
        self.line = b''
        self.thread = threading.Thread(target=self.heartbeat, daemon=True)

    def send(self, data):
        with self.lock:
            self.line = data
            if data:
                self.sock.sendall(data)

    def heartbeat(self):
        while not self.stop.wait(1):
            with self.lock:
                if self.line:
                    self.sock.sendall(self.line)


def request(read, step, encodings, pf):
    update = False
    target = 0 if not step else None
    keys = [(1, 0xffeb), (1, 0xff09), (0, 0xff09), (0, 0xffeb)]
    pressed = None
    while not update or target is None:
        kind = read(1)[0]
        if kind == 0:
            if read(19)[3:16] != pf[:13]:
                raise ValueError('Expected Sharp BGRX format')
        elif kind == 2:
            n = int.from_bytes(read(3)[1:], 'big')
            encodings[:] = struct.unpack(f'>{n}i', read(4*n))
        elif kind == 3:
            read(9)
            update = True
        elif kind == 4:
            if not 1 <= step <= 10 or not keys or struct.unpack('>BxxI', read(7)) != keys.pop(0):
                raise ValueError('Expected Command+Tab')
            if not keys:
                target = step % 2
        elif kind == 5:
            mask, x, y = struct.unpack('>BHH', read(5))
            if step <= 10 or y != 390 or x not in (100, 320, 520):
                raise ValueError('Unexpected pointer')
            if mask == 1 and pressed is None:
                pressed = x
            elif not mask and x == pressed:
                target = (100, 320, 520).index(x)
            else:
                raise ValueError('Expected one left click')
        else:
            raise ValueError(f'Unexpected RFB message {kind}')
    return target


def serve_switch(conn, apps, stream, read, metadata, pf):
    encodings = []
    compressor = zlib.compressobj(4)
    ids = {}
    side = Metadata(metadata)
    side.thread.start()
    try:
        with subprocess.Popen(['build/live/FocusProbe'], stdin=subprocess.PIPE, stdout=subprocess.PIPE) as ax:
            for step in range(45):
                target = request(read, step, encodings, pf)
                app = apps[target]
                side.send(b'')
                app.stdin.write(b'activate\n')
                app.stdin.flush()
                if app.stdout.readline() != b'ok\n':
                    raise RuntimeError(f'Reader activation failed at {step}')
                ax.stdin.write(f'{app.pid}\n'.encode())
                ax.stdin.flush()
                line = ax.stdout.readline()
                if not line:
                    raise RuntimeError(f'FocusProbe exit {ax.wait()} at {step}')
                ctx = json.loads(line)
                token = ctx['scroll_context'], ctx['switch_window']
                if ids.setdefault(target, token) != token or len(set(ids.values())) != len(ids):
                    raise ValueError('Unstable foreground identity')
                control = {43:'frame-first', 44:'expire'}.get(step, 'normal')
                if control != 'frame-first':
                    side.send(line)
                changed = step in (21, 29, 40)
                app.stdin.write(b'scroll 32\n' if changed else b'frame\n')
                app.stdin.flush()
                data = app.stdout.read(640*400*4)
                if len(data) != 640*400*4:
                    raise RuntimeError('Reader capture failure')
                # The bottom strip represents the click targets outside the window.
                data = data[:376*2560] + b'\x32\x25\x19\xff'*(24*640)
                raw = 0 < step <= 42 and step % 8 in (1, 2) and step >= 9
                if raw:
                    payload = data
                else:
                    if 6 not in encodings:
                        raise ValueError('Zlib not negotiated')
                    body = compressor.compress(data) + compressor.flush(zlib.Z_SYNC_FLUSH)
                    payload = struct.pack('>I', len(body)) + body
                if control == 'expire':
                    time.sleep(0.9)
                conn.sendall(struct.pack('>BBHHHHHi', 0,0,1,0,0,640,400,0 if raw else 6)+payload)
                if control == 'frame-first':
                    time.sleep(0.4)
                    side.send(line)
                # Compare end-to-end RGB, ignoring the unused fourth byte.
                rgb = bytearray(data)
                rgb[3::4] = bytes(len(data)//4)
                print(step, target, *token, 'start' if not step else 'tab' if step <= 10 else 'click',
                      'raw' if raw else 'zlib', len(payload), int(changed), control, zlib.crc32(rgb), flush=True)
            ax.stdin.close()
            if ax.wait(timeout=5):
                raise RuntimeError('Probe exit')
        while stream.read(1):
            pass
    finally:
        side.stop.set()
        side.thread.join(2)
