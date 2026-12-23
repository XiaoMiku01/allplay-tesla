"""Check display-area negotiation and both HID slots on the isolated native receiver."""
import os
from pathlib import Path
import plistlib
import re
import subprocess as sp
import sys
import tempfile
import time


def wait_for(path, pattern, count=1):
    deadline = time.monotonic() + 5
    while time.monotonic() < deadline:
        text = path.read_text(errors="replace")
        matches = re.findall(pattern, text)
        if len(matches) >= count:
            return matches[-1]
        time.sleep(.02)
    raise AssertionError((pattern, text))


def receiver(binaries, err, output=sp.DEVNULL, *, native_tags=False):
    tags = "1" if native_tags else "0"
    return sp.Popen(
        [binaries / "test-receiver-touch"], stdin=sp.PIPE, stdout=output, stderr=err,
        env=dict(os.environ, ALLPLAY_RENDER="software", ALLPLAY_MIC="off",
                 ALLPLAY_RAW_TIMING=tags, ALLPLAY_RAW_DECODER=tags, ALLPLAY_RAW_CODEC=tags),
    )


def exercise(binaries, sample, logs):
    server = logs / "receiver.log"
    phone = logs / "phone.log"
    with server.open("wb") as err, receiver(binaries, err) as rx:
        port = wait_for(server, r"Receiver ready: ifname=lo .*port=(\d+)")

        def session(number, commands, expected):
            with phone.open("wb") as out, sp.Popen(
                [binaries / "fake_phone", "--port", port, "--h264", sample,
                 "--frames", "12", "--hold-ms", "1400"], stdout=out, stderr=sp.STDOUT,
            ) as child:
                wait_for(phone, "holding last frame")
                wait_for(server, "Event channel: phone connected", number)
                rx.stdin.write(commands.encode())
                rx.stdin.flush()
                assert child.wait(timeout=6) == 0, phone.read_text()
            reports = re.findall(r"slot0 (\S+) slot1 (\S+)", phone.read_text())
            assert reports == expected, (reports, expected)
            wait_for(server, "video decoded=", number)

        # A single finger remains in slot 0. Lifting it during a pinch must
        # leave slot 1 active at its own position. Reuse slot 0 independently.
        a, b = "down(480,270)", "down(1440,810)"
        c, d = "down(240,135)", "down(1680,945)"
        up, ua, ub, uc = "up(0,0)", "up(480,270)", "up(1440,810)", "up(240,135)"
        session(1, """move2 1440 810
down 480 270
up 480 270
down 480 270
down2 1440 810
move 240 135
move2 1680 945
up 240 135
move2 1440 810
down 480 270
cancel2 0 0
down2 1440 810
cancel 0 0
move 240 135
move2 1680 945
down 480 270
down2 1440 810
""", [(a, up), (ua, up), (a, up), (a, b), (c, b), (c, d), (uc, d), (uc, b),
      (a, b), (a, ub), (a, b), (ua, ub), (a, up), (a, b)])

        # The previous connection ended with two fingers down. Reject stale
        # events and a third contact. Crossing the image edge releases only
        # that slot, while a viewport change releases both in one report.
        session(2, """move 240 135
up2 1440 810
down3 480 270
down2 1440 810
down 480 270
move2 1920 810
down2 1440 810
up2 1440 810
down2 1440 810
viewport 1180 1020
up 480 270
up2 1440 810
""", [(up, b), (a, b), (a, ub), (a, b), (a, ub), (a, b), (ua, ub)])
        rx.stdin.close()
        assert rx.wait(timeout=5) == 0, server.read_text()
        print("PASS native touch: two HID slots, independent lift, cancel, viewport and reconnect")


def exercise_view_areas(binaries, sample, logs, *, ack_only):
    mode = "areas-ack" if ack_only else "areas"
    server = logs / f"{mode}-receiver.log"
    phone = logs / f"{mode}-phone.log"
    # Exercise both the legacy header and the current native supervisor flags.
    # A real software-decoded H.264 picture carries both tags across resizes.
    software_h264 = (1 << 14) | (1 << 12)
    wide = 1920 | (software_h264 if ack_only else 0)
    narrow = wide | 0x10000
    pixels = bytearray(1920 * 1080 * 4)

    def read_plist(name, count=1):
        data = wait_for(phone, rf"{name} plist=([0-9a-f]+)\n", count)
        return plistlib.loads(bytes.fromhex(data))

    with server.open("wb") as err, receiver(binaries, err, sp.PIPE, native_tags=ack_only) as rx:
        port = wait_for(server, r"Receiver ready: ifname=lo .*port=(\d+)")

        def frame():
            # The raw payload stays the same size, even with the split bit set.
            header = rx.stdout.read(4)
            size = rx.stdout.readinto(pixels)
            assert len(header) == 4 and size == len(pixels), server.read_text()
            return int.from_bytes(header, "little")

        def send(stream, command):
            stream.write(command.encode())
            stream.flush()

        # Observe the waiting page before starting the phone. It has neither
        # decoder nor codec bits, even when native tags are enabled.
        status = 1920 | (1 << 31) | (1 << 17)
        if ack_only:
            assert frame() == status

        with phone.open("wb") as out, sp.Popen(
            [binaries / "fake_phone", "--port", port, "--h264", sample, f"--test-view-{mode}",
             "--fps", "15", "--loop", "--seconds", "8", "--hold-ms", "0"],
            stdin=sp.PIPE, stdout=out, stderr=sp.STDOUT,
        ) as child:
            display = read_plist("info")["displays"][0]
            assert display["initialViewArea"] == 0 and display["viewAreaTransitionControl"] is True
            assert display["adjacentViewAreas"] == [1]
            fields = ("originXPixels", "originYPixels", "widthPixels", "heightPixels")
            # The phone's split area is slightly larger than QtCar's 1180x1020 viewport.
            full_area, split_area = display["viewAreas"]
            assert tuple(full_area[k] for k in fields) == (0, 0, 1920, 1080)
            for rect in (split_area, split_area["safeArea"]):
                assert tuple(rect[k] for k in fields) == (0, 0, 1188, 1028), rect
            assert ("viewAreas" in read_plist("setup").get("features", [])) == ack_only
            wait_for(server, "Event channel: phone connected")
            if ack_only:
                # Skip any intermediate connecting page.
                deadline = time.monotonic() + 3
                while (tag := frame()) == status:
                    assert time.monotonic() < deadline, server.read_text()
                assert tag == wide, (tag, server.read_text())
            assert [frame() for _ in range(3)] == [wide] * 3

            expected = []
            timings = []
            reports = r"slot0 (\S+) slot1 (\S+)"
            for index, viewport, old, new, first, last in [
                (1, "1180 1020", wide, narrow, (295, 255), (1179, 1019)),
                (0, "1920 1040", narrow, wide, (480, 270), (1919, 1079)),
            ]:
                requested = time.monotonic()
                send(rx.stdin, f"viewport {viewport}\n")
                command = read_plist("updateViewArea", 2 - index)
                assert command["type"] == "updateViewArea"
                assert command["params"] == {
                    "uuid": display["uuid"], "viewAreaIndex": index,
                    "animationDurationMillis": 10, "adjacentViewAreas": [1 - index],
                }, command

                # With no advertised support even a successful ACK must leave
                # the old area intact beyond the short fallback interval.
                if not ack_only:
                    # An intermediate 1764x1067 frame must not count as full.
                    send(child.stdin, "i")
                    until = time.monotonic() + .6
                    while time.monotonic() < until:
                        tag = frame()
                        assert tag == old, (old, tag, server.read_text())
                    # The target phone rounds the split width down one pixel.
                    send(child.stdin, "r" if index else "0")
                deadline = time.monotonic() + 3
                while (tag := frame()) != new:
                    assert tag == old and time.monotonic() < deadline, (tag, server.read_text())
                if ack_only:
                    # A capable phone may relayout without ever sending area
                    # metadata. Neither direction should switch immediately.
                    ms = round(1000 * (time.monotonic() - requested))
                    assert 50 <= ms < 400, (ms, server.read_text())
                    timings.append(ms)
                assert frame() == new

                # Both areas use the original 1920x1080 HID coordinate system.
                x, y = first
                u, v = last
                send(rx.stdin, f"down {x} {y}\ndown2 {u} {v}\ncancel 0 0\n")
                expected += [(f"down({x},{y})", "up(0,0)"),
                             (f"down({x},{y})", f"down({u},{v})"),
                             (f"up({x},{y})", f"up({u},{v})")]
                wait_for(phone, reports, len(expected))
                assert re.findall(reports, phone.read_text()) == expected

            send(child.stdin, "q")
            assert child.wait(timeout=4) == 0, phone.read_text()
            assert phone.read_text().count("updateViewArea plist=") == 2
        rx.stdin.close()
        assert rx.wait(timeout=5) == 0, server.read_text()
        path = f"ACK fallback {timings} ms" if ack_only else "VideoConfig"
        print(f"PASS native view areas: full/split/full via {path}, frame headers and two HID slots")


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as tmp:
        exercise(Path(sys.argv[1]), sys.argv[2], Path(tmp))
        for ack_only in (False, True):
            exercise_view_areas(Path(sys.argv[1]), sys.argv[2], Path(tmp), ack_only=ack_only)
