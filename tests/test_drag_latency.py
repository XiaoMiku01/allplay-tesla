"""Measure drag delivery during 60 Hz playback over a local viewer socket."""
import array
import os
from pathlib import Path
import re
import socket
import subprocess as sp
import sys
import tempfile
import threading
import time

from test_receiver_touch import wait_for

COUNT = 480
RATE = 120


def measure(binaries, sample, log):
    control, child = socket.socketpair(type=socket.SOCK_SEQPACKET)
    viewer, peer = socket.socketpair()
    env = dict(os.environ, ALLPLAY_RENDER="software", ALLPLAY_MIC="off", ALLPLAY_RAW_TIMING="1",
               ALLPLAY_RAW_DECODER="0", ALLPLAY_RAW_CODEC="0", ALLPLAY_PACING="on")
    with control, child, peer, viewer, log.open("wb") as err, sp.Popen(
        [binaries / "test-receiver-touch", "--service"], stdin=child, stdout=sp.DEVNULL,
        stderr=err, env=env,
    ) as rx:
        child.close()
        control.sendmsg([b"V"], [(socket.SOL_SOCKET, socket.SCM_RIGHTS, array.array("i", [peer.fileno()]))])
        peer.close()
        viewer.sendall(b"timing 1 0\n")
        port = wait_for(log, r"Receiver ready: ifname=lo .*port=(\d+)")
        frames, reports, sent = [], [], []
        received_all = threading.Event()

        def drain():
            pixels = bytearray(1920 * 1080 * 4)
            while True:
                header = viewer.recv(4, socket.MSG_WAITALL)
                if not header:
                    break
                if len(header) != 4 or viewer.recv_into(pixels, len(pixels), socket.MSG_WAITALL) != len(pixels):
                    break
                frames.append((time.monotonic_ns(), int.from_bytes(header, "little")))

        def listen():
            for line in phone.stdout:
                stamp = time.monotonic_ns()
                match = re.search(rb"slot0 (down|up)\((\d+),540\) slot1 up\(0,0\)", line)
                if match:
                    reports.append((stamp, match[1], int(match[2])))
                    if len(reports) == COUNT:
                        received_all.set()

        reader = threading.Thread(target=drain, daemon=True)
        reader.start()
        try:
            with sp.Popen([binaries / "fake_phone", "--port", port, "--h264", sample,
                           "--test-view-areas", "--fps", "60", "--loop", "--seconds", "12",
                           "--hold-ms", "0"], stdin=sp.PIPE, stdout=sp.PIPE, stderr=sp.STDOUT) as phone:
                listener = threading.Thread(target=listen, daemon=True)
                listener.start()
                wait_for(log, r"AllPlay rates ")
                start = time.monotonic()
                for i in range(COUNT):
                    time.sleep(max(0, start + i / RATE - time.monotonic()))
                    action = "down" if i == 0 else "up" if i == COUNT - 1 else "move"
                    x = 240 + 3 * i
                    message = f"{action} {x} 540\n".encode()
                    sent.append((time.monotonic_ns(), x))
                    viewer.sendall(message)
                wait_for(log, r"AllPlay rates ", 3)
                complete = received_all.wait(timeout=2)
                phone.stdin.write(b"q")
                phone.stdin.flush()
                assert phone.wait(timeout=5) == 0
                listener.join(timeout=1)
        finally:
            control.close()
            if rx.poll() is None:
                try:
                    rx.wait(timeout=6)
                except sp.TimeoutExpired:
                    rx.kill()
            reader.join(timeout=1)
        assert rx.returncode == 0, log.read_text()
        assert complete and len(reports) == len(sent), (len(reports), log.read_text()[-800:])
        latency = []
        for i, ((t, x), (r, state, received)) in enumerate(zip(sent, reports)):
            assert state == (b"up" if i == COUNT - 1 else b"down") and 0 <= x - received <= 1
            latency.append((r - t) / 1e6)
        # Only complete, fresh video frames count. Heartbeats, layout redraws
        # and status pages must not inflate FPS.
        moving = [t for t, h in frames if sent[0][0] <= t <= sent[-1][0] and h >> 30 == 3]
        assert len(moving) >= 2 and all(h & 0xffff == 1920 for _, h in frames)
        gaps = [(b - a) / 1e6 for a, b in zip(moving, moving[1:])]
        seconds = (sent[-1][0] - sent[0][0]) / 1e9

        def stats(values):
            values = sorted(values)
            return "/".join(f"{values[round((len(values)-1)*p)]:.2f}" for p in (.5, .95, .99, 1))

        print(f"drag={len(sent)} frames={len(moving)} fps={len(moving)/seconds:.2f} "
              f"p50/p95/p99/max hid_ms={stats(latency)} gap_ms={stats(gaps)} gap_gt25={sum(g>25 for g in gaps)}")
        for line in log.read_text().splitlines():
            if line.startswith(("AllPlay video timing", "AllPlay rates")):
                print(line)


if __name__ == "__main__":
    if not __debug__:
        raise RuntimeError("Run with Python assertions enabled")
    with tempfile.TemporaryDirectory() as tmp:
        measure(Path(sys.argv[1]), Path(sys.argv[2]), Path(tmp) / "receiver.log")
