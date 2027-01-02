"""1080p Mac Mirror viewer. Video transport uses a known OpenSSH host."""

import ctypes as C, mmap, os, secrets, struct, subprocess as sp, sys, time, threading
from pathlib import Path

base = Path(__file__).resolve().parent
if (base / "libs").is_dir():
    sys.path.insert(0, str(base / "libs"))
import queue

try:
    import av
    from av.video.reformatter import VideoReformatter
except (ImportError, OSError):
    av = None
k = C.WinDLL("kernel32", use_last_error=True)
k.SetEvent.argtypes = [C.c_void_p]
k.CreateEventW.argtypes = [C.c_void_p, C.c_int, C.c_int, C.c_wchar_p]
k.CreateEventW.restype = C.c_void_p
k.CreateMutexW.argtypes = [C.c_void_p, C.c_int, C.c_wchar_p]
k.CreateMutexW.restype = C.c_void_p
k.WaitForSingleObject.argtypes = [C.c_void_p, C.c_uint32]
k.ReleaseMutex.argtypes = [C.c_void_p]
k.CloseHandle.argtypes = [C.c_void_p]
k.GetTickCount64.restype = C.c_uint64
N = 1920 * 1080 * 4


def check_read(pipe, n):
    data = pipe.read(n)
    if len(data) != n:
        raise EOFError("Mac sender stopped")
    return data


def read_packets(pipe, packets):
    try:
        while True:
            header = check_read(pipe, 36)
            size, us, skipped, cap, send, write_us, idle = struct.unpack(
                ">IIIQQII", header
            )
            if size > 16000000:
                raise ValueError("invalid packet length")
            data = check_read(pipe, size)
            packets.put(
                (data, us, skipped, cap, send, write_us, idle, time.perf_counter_ns())
            )
    except Exception as err:
        packets.put(err)


def decode(pipe, put):
    packets = queue.Queue(maxsize=12)
    threading.Thread(target=read_packets, args=(pipe, packets), daemon=True).start()
    decoder = av.CodecContext.create("h264", "r")
    decoder.thread_count = 4
    decoder.thread_type = "SLICE"
    convert = VideoReformatter()
    while True:
        item = packets.get()
        if isinstance(item, Exception):
            raise item
        payload, us, dropped, cap, send, write_us, idle, arrival = item
        size = len(payload)
        if not size:
            put(None, 0, 0, 0, 0)
            continue
        start = time.perf_counter()
        for frame in decoder.decode(av.Packet(payload)):
            if (frame.width, frame.height) != (1920, 1080):
                raise ValueError("unsupported resolution")
            rgb = convert.reformat(frame, format="bgra", interpolation="FAST_BILINEAR")
            if rgb.planes[0].line_size != 7680:
                raise ValueError("unexpected pitch")
            put(
                rgb.planes[0],
                size,
                us,
                dropped,
                (time.perf_counter() - start) * 1000,
                cap,
                send,
                write_us,
                idle,
                arrival,
                int(start * 1e9),
            )


def main():
    # This private worker receives the launcher's fully resolved viewer command.
    alias, pid_path, *command = sys.argv[1:]
    if not command or not alias or alias.startswith("-"):
        raise ValueError("Expected SSH alias, viewer PID path and viewer command")
    name = "Local\\MMVideo" + secrets.token_hex(16)
    mutex = k.CreateMutexW(None, 0, name + "_mutex")
    if not mutex:
        raise C.WinError(C.get_last_error())
    mapping = mmap.mmap(-1, N + 64, tagname=name)
    logs = Path(os.environ["LOCALAPPDATA"]) / "MacMirrorVideo"
    logs.mkdir(exist_ok=True)
    stamp = str(time.time_ns())
    trace = logs / ("viewer-" + stamp + ".csv")
    env = dict(os.environ, MAC_MIRROR_SURFACE=name)
    if os.environ.get("MIRROR_LOG") == "1":
        env["MAC_MIRROR_TRACE"] = str(trace)
    connected = k.CreateEventW(None, True, False, name + "_connected")
    if not connected:
        raise C.WinError(C.get_last_error())
    ready = k.CreateEventW(None, False, False, name + "_ready")
    if not ready:
        raise C.WinError(C.get_last_error())
    if av is None:
        print("PyAV unavailable. Using RFB.", flush=True)
        env.pop("MAC_MIRROR_SURFACE", None)
    viewer = sp.Popen(command, env=env)
    Path(pid_path).write_text(str(viewer.pid), encoding="ascii")
    if av is None:
        return
    seq = 0
    with (
        logs / ("video-" + stamp + ".csv")
        if os.environ.get("MIRROR_LOG") == "1"
        else Path(os.devnull)
    ).open("w", buffering=1) as log:
        print(
            "ms,seq,bytes,encode_us,skipped,decode_ms,capture_ns,send_ns,previous_write_us,idle,arrival_ns,start_ns",
            file=log,
        )

        def publish(plane, size, us, dropped, ms, *timing):
            nonlocal seq
            if k.WaitForSingleObject(mutex, 100) not in (0, 128):
                return
            try:
                if plane is not None:
                    seq += 1
                    mapping[64:] = memoryview(plane).cast("B")[:N]
                struct.pack_into("<QQ", mapping, 0, seq, k.GetTickCount64())
            finally:
                k.ReleaseMutex(mutex)
            if plane is not None:
                k.SetEvent(ready)
                print(
                    f"{time.time_ns()/1e6:.3f},{seq},{size},{us},{dropped},{ms:.3f}",
                    *timing,
                    sep=",",
                    file=log,
                )

        # Wait for authenticated RFB desktop before starting screen capture.
        while viewer.poll() is None:
            if k.WaitForSingleObject(connected, 250) == 0:
                break
        if viewer.poll() is not None:
            return
        sender = sp.Popen(
            [
                "ssh",
                "-T",
                "-o",
                "BatchMode=yes",
                "-o",
                "StrictHostKeyChecking=yes",
                "-o",
                "ServerAliveInterval=5",
                "-o",
                "ServerAliveCountMax=2",
                alias,
                'bash "$HOME/Applications/Mac Mirror.app/Contents/Resources/send-video.sh"',
            ],
            stdout=sp.PIPE,
            stdin=sp.DEVNULL,
        )

        def supervise():
            while viewer.poll() is None and k.WaitForSingleObject(connected, 0) == 0:
                time.sleep(0.2)
            if sender.poll() is None:
                sender.terminate()

        threading.Thread(target=supervise, daemon=True).start()
        try:
            decode(sender.stdout, publish)
        except EOFError:
            print("Video ended; reverting to RFB.", flush=True)
        finally:
            if sender.poll() is None:
                sender.terminate()
            sender.wait()
            viewer.wait()
    mapping.close()
    k.CloseHandle(mutex)
    k.CloseHandle(connected)
    k.CloseHandle(ready)


if __name__ == "__main__":
    main()
