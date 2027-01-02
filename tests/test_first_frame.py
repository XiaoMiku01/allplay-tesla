"""Measure complete raw frames on one isolated receiver and two connections."""
from pathlib import Path
import statistics
import subprocess
import sys
import tempfile
import time

from test_receiver_touch import receiver, wait_for


def elapsed(start):
    return round(1000 * (time.perf_counter() - start), 2)


def trial(binaries, sample):
    with tempfile.TemporaryDirectory() as tmp:
        log = Path(tmp) / "receiver.log"
        pixels = bytearray(1920 * 1080 * 4)
        started = time.perf_counter()
        with log.open("wb") as err, receiver(
                binaries, err, subprocess.PIPE, native_tags=True) as rx:
            def status_page():
                header = rx.stdout.read(4)
                assert len(header) == 4 and rx.stdout.readinto(pixels) == len(pixels), log.read_text()
                return int.from_bytes(header, "little") & (1 << 31)

            assert status_page()
            result = [elapsed(started)]
            port = wait_for(log, r"Receiver ready: ifname=lo .*port=(\d+)")
            for i in range(2):
                started = time.perf_counter()
                with subprocess.Popen(
                    [binaries / "fake_phone", "--port", port, "--h264", sample,
                     "--fps", "8", "--frames", "3", "--no-touch", "--hold-ms", "320"],
                    stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                ) as phone:
                    while status_page():
                        assert elapsed(started) < 5000, log.read_text()
                    result.append(elapsed(started))
                    while not status_page():
                        assert elapsed(started) < 5000, log.read_text()
                    assert phone.wait(timeout=5) == 0
                wait_for(log, "video decoded=", i + 1)
            rx.stdin.close()
            assert rx.wait(timeout=5) == 0
            return result


if __name__ == "__main__":
    if not __debug__:
        raise RuntimeError("Run with Python assertions enabled")
    rows = [trial(Path(sys.argv[1]), Path(sys.argv[2])) for _ in range(5)]
    print("PASS median ms to waiting page, first video, reconnect video",
          list(map(statistics.median, zip(*rows))))
