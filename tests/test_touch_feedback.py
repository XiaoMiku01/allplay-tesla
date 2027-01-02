"""Measure a tap to its first complete software-rendered response on loopback.

Generate the local fixture and run from the project root:

    ffmpeg -nostdin -loglevel error -f lavfi -i testsrc2=size=1280x720:rate=60 -t 24 \
        -vf "drawbox=x=0:y=0:w=240:h=128:color=black:t=fill,drawbox=x=32:y=32:w=96:h=64:color=white:t=fill:enable='lt(n,3)',drawbox=x=160:y=32:w=48:h=64:color=white:t=fill" \
        -c:v libx264 -preset veryfast -pix_fmt yuv420p -g 60 -bf 0 -f h264 -y feedback.h264
    python3 -B tests/test_touch_feedback.py /path/to/binaries feedback.h264

Only the first three pictures contain the flash. Playback never loops. Once
fake_phone logs both HID reports, its existing '0' command restarts the clip
at the same geometry. This includes the Python relay, sender tick, repeated
config/IDR, decode, scaling and raw pipe read. It excludes physical input,
phone UI rendering, network transit to a device and display scanout.
"""
from pathlib import Path
import queue
import statistics
import subprocess as sp
import sys
import tempfile
import threading
import time

from test_receiver_touch import receiver, wait_for


def read_frames(stream, frames):
    pixels = bytearray(1920 * 1080 * 4)
    # Sample BGR inside the flash, black surround and permanent white patch.
    offsets = [(96 * 1920 + x) * 4 for x in (84, 120, 156, 216, 276)]
    while True:
        header = stream.read(4)
        if len(header) != 4 or stream.readinto(pixels) != len(pixels):
            return
        stamp = time.monotonic_ns()
        tag = int.from_bytes(header, "little")
        if tag >> 30 == 3:  # Timed fresh video only, no status pages or redraws.
            colors = [pixels[i:i+3] for i in offsets]
            frames.put((stamp, tag, colors))


def read_reports(stream, reports):
    for line in stream:
        if b"slot0 " in line:
            reports.put((time.monotonic_ns(), line))


def measure(rx, phone, frames, reports):
    def frame(deadline):
        try:
            stamp, tag, colors = frames.get(timeout=max(0, deadline - time.monotonic()))
        except queue.Empty:
            raise AssertionError("Timed out waiting for a fresh marker frame") from None
        assert stamp <= deadline * 1e9, "Marker transition timed out"
        assert tag & 0x1ffff == 1920 | (1 << 14) | (1 << 12), hex(tag)
        assert max(colors[3]) < 40 and min(colors[4]) > 215, ("Wrong fixture", colors)
        flash = b"".join(colors[:3])
        assert max(flash) < 40 or min(flash) > 215, ("Ambiguous marker", flash)
        # The header carries the low 13 bits of CLOCK_MONOTONIC arrival in ms.
        now_ms = stamp // 1_000_000
        age = (now_ms - (tag >> 17)) & 0x1fff
        assert age <= 2000, ("Stale frame", age)
        return stamp, now_ms - age, min(flash) > 215

    def settle():
        # Drain the full flash before arming another tap. A second edge here
        # would be unrelated to any HID report.
        deadline = time.monotonic() + 2
        while frame(deadline)[2]:
            pass
        for _ in range(2):
            assert not frame(deadline)[2], "Unsolicited flash"

    settle()
    samples = []
    for i in range(48):
        time.sleep((i * 7 % 17) / 1000)  # Vary tap phase across the 60 Hz tick.
        x = 240 + 30 * i  # Distinct and exactly representable in normalized HID space.
        command = f"down {x} 540\nup {x} 540\n".encode()
        start = time.monotonic_ns()
        rx.stdin.write(command)
        rx.stdin.flush()
        for action in ("down", "up"):
            stamp, line = reports.get(timeout=2)
            expected = f"slot0 {action}({x},540) slot1 up(0,0) ".encode()
            assert stamp >= start and expected in line, (i, expected, line)

        trigger = time.monotonic_ns()
        phone.stdin.write(b"0")
        phone.stdin.flush()
        deadline = time.monotonic() + 2
        while True:
            stamp, arrival_ms, white = frame(deadline)
            if white:
                assert stamp >= trigger and arrival_ms >= trigger // 1_000_000, ("Early flash", i)
                samples.append((stamp - start) / 1e6)
                break
        settle()
    return sorted(samples)


def exercise(binaries, sample, log):
    frames, reports = queue.Queue(), queue.Queue()
    with log.open("wb") as err, receiver(binaries, err, sp.PIPE, native_tags=True) as rx:
        reader = threading.Thread(target=read_frames, args=(rx.stdout, frames), daemon=True)
        reader.start()
        try:
            port = wait_for(log, r"Receiver ready: ifname=lo .*port=(\d+)")
            rx.stdin.write(b"timing 1 0\n")
            rx.stdin.flush()
            with sp.Popen([binaries / "fake_phone", "--port", port, "--h264", sample,
                           "--test-view-areas", "--fps", "60", "--seconds", "22",
                           "--hold-ms", "0"], stdin=sp.PIPE, stdout=sp.PIPE, stderr=sp.STDOUT) as phone:
                listener = threading.Thread(target=read_reports, args=(phone.stdout, reports), daemon=True)
                listener.start()
                try:
                    wait_for(log, "Event channel: phone connected")
                    samples = measure(rx, phone, frames, reports)
                    phone.stdin.write(b"q")
                    phone.stdin.flush()
                    assert phone.wait(timeout=4) == 0
                finally:
                    if phone.poll() is None:
                        phone.kill()
                    listener.join(timeout=1)
                assert not listener.is_alive() and reports.empty(), "Unexpected HID reports"
            rx.stdin.close()
            assert rx.wait(timeout=4) == 0, log.read_text()
        finally:
            if rx.poll() is None:
                rx.kill()
            reader.join(timeout=1)
    p95 = samples[(95 * len(samples) - 1) // 100]
    print(f"PASS loopback taps={len(samples)} tap_to_raw_frame_ms p50/p95/max="
          f"{statistics.median(samples):.2f}/{p95:.2f}/{samples[-1]:.2f}")


if __name__ == "__main__":
    if not __debug__:
        raise RuntimeError("Run with Python assertions enabled")
    with tempfile.TemporaryDirectory() as tmp:
        exercise(Path(sys.argv[1]), Path(sys.argv[2]), Path(tmp) / "receiver.log")
