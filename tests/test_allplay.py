"""End-to-end loopback test. Run as a non-root user on a fresh Xvfb.

xvfb-run -a -s '-screen 0 1920x1200x24' python3 test_allplay.py \
    /dir/of/binaries sample.h264 tone.aac [--hold-ms 26000]

Use the 1280x720, 30 fps moving test pattern and 48 kHz stereo ADTS sample.
"""
import argparse
import ctypes as c
import os
from pathlib import Path
import re
import signal
import subprocess as sp
import tempfile
import time
from contextlib import contextmanager

import test_carplay_view as v


@contextmanager
def process(command, log, **kwargs):
    with log.open("wb") as stream:
        kwargs.setdefault("stdout", stream)
        with sp.Popen(command, stderr=stream, stdin=sp.DEVNULL, **kwargs) as child:
            try:
                yield child
            finally:
                if child.poll() is None:
                    child.terminate()
                    try:
                        child.wait(timeout=4)
                    except sp.TimeoutExpired:
                        child.kill()


def read(path):
    return path.read_text(errors="replace")


def workers(path):
    fields = read(path).split()
    if len(fields) == 3 and all(field.isdigit() for field in fields):
        record = tuple(map(int, fields))
        if all(record):
            return record


def connect_view():
    win = v.wait_for(v.find_window)
    left = v.geometry(win)["X"]
    assert left >= 1920
    v.composite.XCompositeRedirectWindow(v.display, win, 0)
    # The waiting page or a static frame may already have been presented.
    v.x11.XClearArea(v.display, win, 0, 0, 0, 0, True)
    v.x11.XSync(v.display, False)
    return win, left


@contextmanager
def pixmap(win, width=1180):
    # A resize replaces the redirected backing pixmap even for the same XID.
    v.wait_for(lambda: v.geometry(win)["WIDTH"] == width)
    pix = v.composite.XCompositeNameWindowPixmap(v.display, win)
    try:
        yield pix
    finally:
        v.x11.XFreePixmap(v.display, pix)


def samples(pix):
    # Includes the animated region of testsrc2 near the bottom right.
    return tuple(v.pixel(pix, x, y) for x, y in
                 [(300, 300), (537, 610), (817, 430), (1000, 680), (1032, 294)])


def video(pix):
    image = samples(pix)
    return image if len(set(image)) >= 3 else None


def waiting_page(pix):
    # Compare the rendered title and status text too. A blank canvas with
    # the right background colour must not pass a disconnect check.
    return samples(pix) + tuple(v.pixel(pix, x, y) for y in (468, 565)
                                for x in range(460, 721, 8))


def take_request():
    kind, fmt, n, extra = c.c_ulong(), c.c_int(), c.c_ulong(), c.c_ulong()
    buf = c.c_void_p()
    assert v.x11.XGetWindowProperty(v.display, root, request, 0, 1, True, 6,
                                    c.byref(kind), c.byref(fmt), c.byref(n),
                                    c.byref(extra), c.byref(buf)) == 0
    if buf:
        try:
            assert (kind.value, fmt.value, n.value, extra.value) == (6, 32, 1, 0)
            return c.c_ulong.from_address(buf.value).value
        finally:
            v.x11.XFree(buf)


def publish(width, height):
    values = (c.c_ulong * 3)(width, height, 0)
    v.x11.XChangeProperty(v.display, root, layout, 6, 32, 0, values, 3)
    v.x11.XSync(v.display, False)


class Phone:
    def __init__(self, log):
        self.log = log
        self.expected = []

    def reports(self):
        return re.findall(r"slot0 (down|up)\((\d+),(\d+)\)", read(self.log))

    def expect(self, phase, x, y):
        self.expected.append((phase, str(x), str(y)))
        # Wait for each decrypted contact before sending the next snapshot.
        # Include the entire history to catch any leaked control/black-bar taps.
        v.wait_for(lambda: len(self.reports()) >= len(self.expected))
        assert self.reports() == self.expected, (self.reports(), self.expected)

    def click(self, win, left, x, y, phone_x, phone_y):
        for kind, phase in [(4, "down"), (5, "up")]:
            v.root_pointer(win, kind, x, y, left)
            self.expect(phase, phone_x, phone_y)

    def check(self, child, server_log, session):
        assert child.wait(timeout=10) == 0, read(self.log)
        assert self.reports() == self.expected, (self.reports(), self.expected)
        sent = read(self.log)
        assert sent.count("PV-M4 OK") == 1
        pictures = int(re.search(r"streaming finished: (\d+) frames", sent)[1])
        packets = int(re.search(r"audio streaming finished: (\d+) AAC", sent)[1])
        v.wait_for(lambda: read(server_log).count("Control connection dropped; session state reset") >= session)
        v.wait_for(lambda: read(server_log).count("video decoded=") >= session)
        log = read(server_log)
        frames = re.findall(r"video decoded=(\d+) written=(\d+)", log)
        audio = re.findall(r"audio packets=(\d+) pcm_frames=(\d+) samples_per_channel=(\d+)", log)
        assert len(frames) == len(audio) == session, (frames, audio)
        decoded, written = map(int, frames[-1])
        assert decoded == pictures > 0 and written > 0, (frames, pictures)
        if session == 1:
            # Decoding must continue on the same screen stream after audio stops.
            teardown = re.search(r"audio TEARDOWN OK after (\d+) frames", sent)
            assert teardown and 0 < int(teardown[1]) < decoded, sent
            print("OK: type 102 audio removed from feedback, video and HID stayed active")
        assert tuple(map(int, audio[-1])) == (packets, packets, packets * 1024) and packets > 0, audio
        print(f"OK: session {session}, decoded {decoded}/{pictures}, wrote {written}, AAC {packets} to PCM")


def run(args, logs, supervisor, status):
    server_log = logs / "supervisor.log"
    port = v.wait_for(lambda: re.search(r"Receiver ready: .*port=(\d+)", read(server_log)))[1]
    source, viewer, generation = v.wait_for(lambda: workers(status))
    win, left = connect_view()
    assert v.wait_for(take_request) == 4
    with pixmap(win) as pix:
        v.wait_for(lambda: v.pixel(pix, 8, 8) == 0x101823)
        idle = waiting_page(pix)
        assert len(set(idle)) > 1

    command = [args.binaries / "fake_phone", "--port", port, "--fps", "30",
               "--h264", args.video.resolve(), "--aac", args.audio.resolve(), "--hold-ms"]
    phone = Phone(logs / "phone.log")
    with process(command + [str(args.hold_ms), "--teardown-audio"], phone.log) as child:
        with pixmap(win) as pix:
            first = v.wait_for(lambda: video(pix))
            v.wait_for(lambda: video(pix) and samples(pix) != first)
            for x, y in [(648, 180), (125, 510), (648, 800), (1162, 510)]:
                v.root_click(win, x, y, left)
            # Drag into the picture from a bar, then leave the picture from
            # a valid press. Only the latter should release a phone contact.
            v.root_pointer(win, 4, 648, 180, left)
            v.root_pointer(win, 6, 648, 510, left)
            v.root_pointer(win, 5, 648, 510, left)
            for x, y, code in [(1039, 85, 3), (68, 510, 1)]:
                v.root_click(win, x, y, left)
                assert v.wait_for(take_request) == code
            for point in [(264, 294, 160, 90), (1032, 294, 1120, 90),
                          (648, 510, 640, 360), (264, 726, 160, 630),
                          (1032, 726, 1120, 630)]:
                phone.click(win, left, *point)
            v.root_pointer(win, 4, 264, 294, left)
            phone.expect("down", 160, 90)
            v.root_pointer(win, 6, 264, 180, left)
            phone.expect("up", 160, 90)
            v.root_pointer(win, 5, 264, 294, left)
            v.root_pointer(win, 4, 648, 510, left)
            phone.expect("down", 640, 360)
        publish(1920, 1180)
        phone.expect("up", 640, 360)
        with pixmap(win, 1920) as pix:
            v.wait_for(lambda: video(pix))
            phone.click(win, left, 988, 612, 640, 360)
        publish(1180, 1020)
        print("OK: moving video, five HID pairs, bars, lock, handle and resize cancellation")

        with pixmap(win) as pix:
            v.wait_for(lambda: video(pix))
            v.wait_for(lambda: "holding last frame" in read(phone.log) or child.poll() is not None)
            assert child.poll() is None, read(phone.log)
            held = time.monotonic()
            v.root_pointer(win, 4, 264, 294, left)
            phone.expect("down", 160, 90)
        assert os.getpgid(viewer) == supervisor.pid
        os.kill(viewer, signal.SIGKILL)
        phone.expect("up", 160, 90)
        replacement = v.wait_for(lambda: workers(status))
        assert replacement[0] == source and replacement[1] != viewer
        assert replacement[2] == generation + 1
        win, left = connect_view()
        assert v.wait_for(take_request) == 4
        with pixmap(win) as pix:
            still = v.wait_for(lambda: video(pix))
            # For the long run, keep checking the same static frame beyond
            # both RTSP's 5s read timeout and the supervisor's 20s watchdog.
            deadline = held + args.hold_ms / 1000 - 1
            while time.monotonic() < deadline:
                assert child.poll() is None and workers(status) == replacement
                assert samples(pix) == still
                time.sleep(0.2)
            phone.click(win, left, 648, 510, 640, 360)
            phone.check(child, server_log, 1)
            v.wait_for(lambda: waiting_page(pix) == idle)
        print(f"OK: retained receiver {source}, restarted view, {args.hold_ms} ms hold, cleared video")

    phone = Phone(logs / "reconnect.log")
    with process(command + ["500"], phone.log) as child, pixmap(win) as pix:
        v.wait_for(lambda: video(pix))
        phone.click(win, left, 648, 510, 640, 360)
        phone.check(child, server_log, 2)
        v.wait_for(lambda: waiting_page(pix) == idle)
    assert workers(status) == replacement and "No frame heartbeat" not in read(server_log)
    print("OK: reconnect, decrypted touch and return to waiting page")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binaries", type=Path)
    parser.add_argument("video", type=Path)
    parser.add_argument("audio", type=Path)
    parser.add_argument("--hold-ms", type=int, default=4000)
    args = parser.parse_args()
    if not __debug__ or os.geteuid() == 0:
        parser.error("Run as a non-root user with Python assertions enabled")
    if not 3000 <= args.hold_ms <= 3600000:
        parser.error("Use --hold-ms 3000..3600000 to allow the view to restart")
    args.binaries = args.binaries.resolve()

    v.x11 = c.CDLL("libX11.so.6")
    v.composite = c.CDLL("libXcomposite.so.1")
    v.x11.XOpenDisplay.restype = v.x11.XGetImage.restype = c.c_void_p
    v.composite.XCompositeNameWindowPixmap.restype = c.c_ulong
    v.display = c.c_void_p(v.x11.XOpenDisplay(None))
    if not v.display or v.find_window():
        parser.error("Use a fresh Xvfb display")
    root = v.x11.XDefaultRootWindow(v.display)
    layout = v.x11.XInternAtom(v.display, b"_QEMU_CARPLAY_LAYOUT", False)
    request = v.x11.XInternAtom(v.display, b"_QEMU_CARPLAY_REQUEST", False)
    logs = Path(tempfile.mkdtemp(prefix="allplay-test-", dir=".")).resolve()
    print("Logs:", logs, flush=True)
    status = logs / "workers"
    try:
        with status.open("wb") as stream, process(
                ["./carplay-supervisor", "--allplay"], logs / "supervisor.log",
                cwd=args.binaries, stdout=stream) as supervisor:
            run(args, logs, supervisor, status)
    finally:
        v.x11.XDeleteProperty(v.display, root, layout)
        v.x11.XDeleteProperty(v.display, root, request)
        v.x11.XCloseDisplay(v.display)
