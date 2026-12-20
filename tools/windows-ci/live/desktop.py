"""Restricted RFB bridge for two foreground macOS applications. No frame files."""
import contextlib
import json
import os
import socket
import struct
import subprocess
import sys
import tempfile
import time
import zlib
from pathlib import Path
from fixture import handshake, SIZE, PF
from switch_fixture import Metadata

def editors():
    return set(subprocess.run(['pgrep','-x','TextEdit'],capture_output=True,text=True).stdout.split())

@contextlib.contextmanager
def real_apps():
    docs=Path('/opt/homebrew/share/doc/git-doc')
    before=editors()
    with tempfile.TemporaryDirectory(prefix='mirror-chrome-') as profile:
        chrome=subprocess.Popen(['/Applications/Google Chrome.app/Contents/MacOS/Google Chrome',
            '--user-data-dir='+profile,'--window-size=860,640','--window-position=60,65','--no-first-run','--no-default-browser-check','--disable-background-networking',
            '--disable-sync','--app='+(docs/'MyFirstContribution.html').as_uri()],stdout=subprocess.DEVNULL,stderr=subprocess.DEVNULL)
        editor=None
        try:
            # Wait for the isolated browser to finish launching before opening
            # the second app. A cold launch may outlast the editor's activation.
            subprocess.run(['build/live/Desktop',str(chrome.pid),'--browser-ready'],check=True,timeout=75)
            subprocess.run(['open','-n','-a','TextEdit',str(docs/'git.adoc'),'--args','-ApplePersistenceIgnoreState','YES'],check=True)
            with subprocess.Popen(['build/live/Desktop',str(chrome.pid),*before],stdin=subprocess.PIPE,stdout=subprocess.PIPE) as gui:
                try:
                    if gui.stdout.readline()!=b'ready\n':raise RuntimeError('Desktop setup failed')
                    def send(cmd):
                        gui.stdin.write((cmd+'\n').encode())
                        gui.stdin.flush()
                        if cmd.startswith('focus'):
                            return int(gui.stdout.readline())
                        data=gui.stdout.read(SIZE)
                        if len(data)!=SIZE:raise RuntimeError('Window capture failed')
                        return data
                    editor=send('focus 1')
                    yield send
                finally:
                    gui.stdin.close()
        finally:
            if editor and str(editor) in editors()-before:
                subprocess.run(['osascript','-l','JavaScript','-e',f'ObjC.import("AppKit"); $.NSRunningApplication.runningApplicationWithProcessIdentifier({editor}).terminate'],stdout=subprocess.DEVNULL)
            chrome.terminate()
            chrome.wait(timeout=12)
            time.sleep(.5)

def displacement(before, after):
    """Require an exact and unambiguous RGB overlap in the calibration frames."""
    if len(before) != SIZE or len(after) != SIZE:
        raise ValueError('Unexpected capture size')
    a,b=bytearray(before),bytearray(after)
    a[3::4]=b[3::4]=bytes(SIZE//4)
    if a==b:
        return 0
    matches=[d for d in (24,48) if a[d*2560:]==b[:-d*2560]]
    return matches[0] if len(matches)==1 else 0


def prime(send):
    # Only the Mac knows the calibration. Neither renderer nor learner sees
    # these warm-up images or the chosen CGEvent magnitude.
    amounts=[0,0]
    for i in (1,0):
        send(f'focus {i}')
        time.sleep(.3)
        frame=send(f'capture {i}')
        if len(set(frame[1::4]))<16:
            raise RuntimeError('Empty window')
        for amount in (24,48):
            shifted=send(f'wheel {i} -{amount}')
            delta=displacement(frame, shifted)
            if not delta:
                time.sleep(.25)
                shifted=send(f'capture {i}')
                delta=displacement(frame, shifted)
            if delta==48:
                amounts[i]=amount
                break
            if delta!=24:
                raise RuntimeError(f'Unexpected calibration movement in app {i}')
            frame=shifted
        if not amounts[i]:
            raise RuntimeError(f'Cannot reproduce 48-pixel movement in app {i}')
    return amounts


def test():
    with real_apps() as send:
        print(json.dumps(dict(wheel_units=prime(send),target_px=48)))


def receive(read, step, encodings):
    update=False
    command='focus' if step==0 else None
    chord=[(1,0xffeb),(1,0xff09),(0,0xff09),(0,0xffeb)]
    switching=1<=step<=16 or step==37
    while not update or command is None:
        kind=read(1)[0]
        if kind==0:
            if read(19)[3:16]!=PF[:13]: raise ValueError('Sharp pixel format required')
        elif kind==2:
            count=int.from_bytes(read(3)[1:],'big')
            encodings[:]=struct.unpack(f'>{count}i',read(4*count))
        elif kind==3:
            read(9)
            update=True
        elif kind==4:
            if not switching or not chord or struct.unpack('>BxxI',read(7))!=chord.pop(0):
                raise ValueError('Unexpected key')
            if not chord:command='focus'
        elif kind==5:
            mask,x,y=struct.unpack('>BHH',read(5))
            if not mask:continue
            if switching or command or (x,y)!=(320,200) or mask not in (8,16):
                raise ValueError('Unexpected pointer event')
            command='up' if mask==8 else 'down'
        else:raise ValueError('Unexpected RFB message')
    return command

def serve(send,conn,stream,read,side,probe,amounts=(24,24)):
    encodings=[]
    identities={}
    history=os.getenv('MIRROR_DESKTOP_PRIORS')
    priors=json.loads(Path(history).read_text()) if history else None
    compressor=zlib.compressobj(4)
    app=0
    prior=None
    for step in range(58):
        cmd=receive(read,step,encodings)
        if cmd=='focus':
            if step: app^=1
            pid=send(f'focus {app}')
            probe.stdin.write(f'{pid}\n'.encode())
            probe.stdin.flush()
            info=json.loads(probe.stdout.readline())
            token=(info['scroll_context'],info['switch_window'])
            if identities.setdefault(app,token)!=token or len(set(identities.values()))!=len(identities):
                raise ValueError('Window changed')
            if step<=16:
                info['switch_h']=400
                if priors is not None:
                    prior=priors[app]
                    # Resolve the predicted label to an identity observed in
                    # this connection. Never pass the next test action.
                    info.update(learning=True,step_gain_milli=prior['gain'],
                                switch_prior=identities.get(prior['next'],(0,0))[0])
                side.send((json.dumps(info)+'\n').encode())
                if step==16:side.stop.set()
            data=send(f'capture {app}')
        else:
            amount=amounts[app] if cmd=='up' else -amounts[app]
            data=send(f'wheel {app} {amount}')
        if 6 not in encodings:raise ValueError('Zlib missing')
        frame=bytearray(data)
        frame[3::4]=b'\xff'*(SIZE//4)
        body=compressor.compress(frame)+compressor.flush(zlib.Z_SYNC_FLUSH)
        conn.sendall(struct.pack('>BBHHHHHiI',0,0,1,0,0,640,400,6,len(body))+body)
        opaque_crc=zlib.crc32(frame)
        frame[3::4]=bytes(SIZE//4)
        # Independently compare overlapping RGB on the Mac at the requested offset.
        mismatch=-1
        if cmd!='focus':
            a,b=(prior,frame) if cmd=='down' else (frame,prior)
            mismatch=sum(a[j+48*2560]!=b[j] for j in range(0,352*2560,284))
            if not mismatch and a[48*2560:] != b[:-48*2560]:
                mismatch=1
        print(step,app,*token,cmd,len(body),zlib.crc32(frame),mismatch,int(frame!=prior),opaque_crc,flush=True)
        prior=frame
    while stream.read(1):pass

def main(port):
    with real_apps() as send,subprocess.Popen(['build/live/FocusProbe'],stdin=subprocess.PIPE,stdout=subprocess.PIPE) as probe:
        try:
            amounts=prime(send)
            if report:=os.getenv('MIRROR_DESKTOP_CALIBRATION'):
                Path(report).write_text(json.dumps(dict(wheel_units=amounts,target_px=48))+'\n')
            with socket.create_connection(('127.0.0.1',port),timeout=45) as sock:
                stream,read=handshake(sock)
                with socket.create_connection(sock.getpeername()) as meta:
                    side=Metadata(meta)
                    side.thread.start()
                    try:serve(send,sock,stream,read,side,probe,amounts)
                    finally:
                        side.stop.set()
                        side.thread.join(2)
        finally:probe.stdin.close()

if __name__=='__main__':
    if len(sys.argv)==1:test()
    elif sys.argv[2:]==['desktop']:main(int(sys.argv[1]))
    else:raise SystemExit('Expected IAP port and desktop mode')
