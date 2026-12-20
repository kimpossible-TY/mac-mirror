"""Reverse RFB 3.8 server. Only exposes generated AppKit documents."""
import contextlib
import socket
import struct
import subprocess
import sys

SIZE = 640 * 400 * 4
PF = struct.pack('>BBBBHHHBBBxxx', 32,24,0,1,255,255,255,16,8,0)


@contextlib.contextmanager
def readers(names=('A','B')):
    apps = []
    try:
        for name in names:
            apps.append(subprocess.Popen(['build/live/Reader',name],stdin=subprocess.PIPE,
                                         stdout=subprocess.PIPE))
        yield apps
    finally:
        for app in apps:
            app.terminate()
            app.wait()


def render(app, dy=0):
    app.stdin.write(f'scroll {dy}\n'.encode() if dy else b'focus\n')
    app.stdin.flush()
    data = app.stdout.read(SIZE)
    if len(data) != SIZE:
        raise RuntimeError('Test reader lost focus or could not scroll')
    return data


def warm_readers(apps):
    # Confirm AppKit can draw every document before opening the IAP streams.
    # This is local only. Neither the predictor nor the helper has started.
    for index, app in enumerate(apps):
        data = render(app)
        b, g, r, x = data[:4]
        background = (b==g==r==255, b==g==r==0, b>g>r>100)[index]
        if not background or x != 255 or any(len(set(data[c::4])) < 8 for c in (0,1,2)):
            raise RuntimeError('Reader text did not render')


def movement(step, index, paired):
    """Only the Mac knows the gain, small variation and near-boundary step."""
    if step % (6 if paired else 5) == 0:
        return 0
    if not paired:
        return 48
    gain = (32, 48)[index]
    gain = {14: 36, 21: 16}.get(step % 48, gain)
    return -gain if step % 6 == 4 else gain


def update(data, dy, copy_rect):
    if not dy or not copy_rect:
        return struct.pack('>BBHHHHHi',0,0,1,0,0,640,400,0)+data
    # Copy the overlap first, then fill just the newly exposed raw rows.
    height = abs(dy)
    y = 400-height if dy > 0 else 0
    return (struct.pack('>BBH', 0, 0, 2)
            + struct.pack('>HHHHiHH', 0, max(0,-dy), 640, 400-height, 1, 0, max(0,dy))
            + struct.pack('>HHHHi', 0, y, 640, height, 0)
            + data[y*2560:(y+height)*2560])


def handshake(conn):
    conn.settimeout(45)
    stream = conn.makefile('rb')

    def read(n):
        data = stream.read(n)
        if len(data) != n:
            raise EOFError('RFB connection closed')
        return data

    conn.sendall(b'RFB 003.008\n')
    if read(12) != b'RFB 003.008\n':
        raise ValueError('RFB version')
    conn.sendall(b'\x01\x01')
    if read(1) != b'\x01':
        raise ValueError('RFB security type')
    conn.sendall(bytes(4))
    read(1)
    conn.sendall(struct.pack('>HH',640,400)+PF+struct.pack('>I',6)+b'Reader')
    return stream, read


def serve(conn, apps, paired=False):
    stream, read = handshake(conn)
    request = False
    command = 'focus'
    index = 0
    previous = None
    encodings = ()
    for step in range(97 if paired else 31):
        while not request or not command:
            kind = read(1)[0]
            if kind == 0:
                if read(19)[3:16] != PF[:13]:
                    raise ValueError('Expected Sharp BGRX format')
            elif kind == 2:
                n = int.from_bytes(read(3)[1:],'big')
                encodings = struct.unpack(f'>{n}i',read(4*n))
            elif kind == 3:
                read(9)
                request = True
            elif kind == 4:
                down, key = struct.unpack('>BxxI',read(7))
                if down and key == 0xff09:
                    index ^= 1
                    command = 'focus'
            elif kind == 5:
                mask, x, y = struct.unpack('>BHH',read(5))
                if mask:
                    if mask not in (8,16) or (x,y) != (320,200):
                        raise ValueError('Unexpected wheel')
                    command = 'up' if mask == 8 else 'down'
            else:
                raise ValueError(f'Unexpected RFB message {kind}')
        dy = movement(step, index, paired)
        if command != ('focus' if not dy else 'up' if dy < 0 else 'down'):
            raise ValueError('Unexpected input sequence')
        data = render(apps[index],dy)
        if data == previous or (dy > 0 and previous[dy*2560:] != data[:-dy*2560]) or (
                dy < 0 and previous[:dy*2560] != data[-dy*2560:]):
            raise ValueError('Document motion mismatch')
        copy_rect = paired and step <= 48 and dy != 0
        if copy_rect and 1 not in encodings:
            raise ValueError('CopyRect is not negotiated')
        if paired:
            print(step,index,command,dy,'copy' if copy_rect else 'raw',flush=True)
        else:
            print(step,index,'scroll' if dy else 'focus',flush=True)
        conn.sendall(update(data,dy,copy_rect))
        previous = data
        request, command = False, None
    while stream.read(1):
        pass


if __name__ == '__main__':
    switch = sys.argv[2:] == ['switch']
    with readers('ABC' if switch else 'AB') as apps:
        if len(sys.argv)==1:
            for i in [0,1,0]:
                first = render(apps[i])
                second = render(apps[i],48)
                if first == second or first[48*2560:] != second[:-48*2560]:
                    raise RuntimeError('Scroll mismatch')
        else:
            if switch:
                warm_readers(apps)
            with socket.create_connection(('127.0.0.1',int(sys.argv[1]))) as sock:
                if switch:
                    from switch_fixture import serve_switch
                    stream, read = handshake(sock)
                    # Open the second IAP connection only after the RFB handshake.
                    with socket.create_connection(sock.getpeername()) as metadata:
                        serve_switch(sock, apps, stream, read, metadata, PF)
                else:
                    serve(sock,apps,sys.argv[2:] == ['scroll'])
