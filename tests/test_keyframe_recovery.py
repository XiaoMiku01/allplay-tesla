"""A lost recovery request must retry, then stop when an IDR is delivered."""
from pathlib import Path
import re
import subprocess as sp
import sys
import tempfile
import time

from test_receiver_touch import receiver, wait_for
from test_video_pacing import RATES, send


def exercise(binaries, sample, logs):
    server, phone = logs / "receiver.log", logs / "phone.log"
    command = r"event channel received type=forceKeyFrame"
    with server.open("wb") as err, receiver(binaries, err) as rx:
        port = wait_for(server, r"Receiver ready: ifname=lo .*port=(\d+)")
        # The fixture has a 30-picture GOP. At 5 fps the next natural IDR is
        # six seconds away, leaving time to ignore the first request.
        with phone.open("wb") as out, sp.Popen(
            [binaries / "fake_phone", "--port", port, "--h264", sample,
             "--test-view-areas", "--fps", "5", "--loop", "--seconds", "27", "--hold-ms", "0"],
            stdin=sp.PIPE, stdout=out, stderr=sp.STDOUT,
        ) as child:
            wait_for(server, RATES)
            assert not re.search(command, phone.read_text())
            start = time.monotonic()
            send(rx.stdin, "test-fallback 0 0\n")
            wait_for(phone, command)
            assert time.monotonic() - start < 1, "first recovery request delayed"
            wait_for(phone, command, 2)
            send(child.stdin, "0")  # Repeat the same geometry, starting on an IDR.
            stamps = re.findall(r"Screen keyframe request=recovery sent=1 mono_ms=(\d+)", server.read_text())
            assert len(stamps) == 2 and int(stamps[1]) - int(stamps[0]) >= 1000, stamps
            # Cross at least two former five-second timer deadlines.
            recovered = time.monotonic()
            count = len(re.findall(RATES, server.read_text()))
            while time.monotonic() - recovered < 10.5:
                count += 1
                last = wait_for(server, RATES, count)
            assert float(re.search(r"submitted_fps=([\d.]+)", last)[1]) >= 4, last
            send(child.stdin, "q")
            assert child.wait(timeout=5) == 0
            assert len(re.findall(command, phone.read_text())) == 2, "unexpected keyframe request"
        wait_for(server, "video decoded=")
        rx.stdin.close()
        assert rx.wait(timeout=5) == 0
    counts = re.findall(r"Screen read .*?gated=(\d+) failed=(\d+)", server.read_text())
    assert sum(int(f) for _, f in counts) == 1 and sum(int(g) for g, _ in counts) > 0, counts
    print("PASS immediate keyframe request, lost request retry, IDR recovery and no periodic requests")


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as tmp:
        exercise(Path(sys.argv[1]), sys.argv[2], Path(tmp))
