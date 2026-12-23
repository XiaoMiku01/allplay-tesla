"""Exercise timed, untimed and unpaced video on the isolated loopback receiver."""
import os
from pathlib import Path
import re
import subprocess as sp
import sys
import tempfile

from test_receiver_touch import wait_for


RATES = r"AllPlay rates [^\n]+\n"
HID = r"slot0 (\S+) slot1 (\S+)"


def send(stream, text):
    stream.write(text.encode())
    stream.flush()


def fields(line):
    return dict(re.findall(r"(\w+)=(\S+)", line))


def check_timing(log, timed):
    def sample(label):
        line = next(line for line in log.splitlines() if label in line)
        values = fields(line)
        assert int(values["mono_ms"]) > 0, line
        return values

    source = sample("Screen timing ")
    read = sample("Screen read ")
    output = sample("AllPlay video timing ")
    assert source["mono_ms"] == read["mono_ms"], log
    if timed:
        # The simulated sender uses its frame index, independent of actual
        # execution speed. Only its timestamps must match 60 Hz precisely.
        assert source["src_fps"] == "60.00" and source["pts_missing"] == "0", source
        assert source["pts_ms"] == "16.67/16.67/16.67", source
    else:
        assert source["pts_missing"] == source["frames"], source
        assert source["pts_ms"] == source["abs_err_ms"] == "-", source
    assert read["gated"] == read["failed"] == "0", read
    for stats, names in [(source, ("rx_ms",)), (read, ("header_ms", "body_ms", "parse_ms", "feed_ms")),
                         (output, ("rx_decode_ms", "rx_submit_ms"))]:
        for key in names:
            median, p95, maximum = map(float, stats[key].split("/"))
            assert 0 <= median <= p95 <= maximum, stats


def exercise(binaries, sample, logs, enabled):
    server = logs / "receiver.log"
    phone = logs / "phone.log"
    env = dict(os.environ, ALLPLAY_RENDER="software", ALLPLAY_MIC="off",
               ALLPLAY_PACING="on" if enabled else "off")
    with server.open("wb") as err, sp.Popen(
        [binaries / "test-receiver-touch"], stdin=sp.PIPE, stdout=sp.DEVNULL,
        stderr=err, env=env,
    ) as rx:
        port = wait_for(server, r"Receiver ready: ifname=lo .*port=(\d+)")

        def session(number, *, timed, drag=False):
            prefix = server.read_text()
            before = len(re.findall(RATES, prefix))
            # The view-area test mode accepts 'q' on stdin. End on a completed
            # statistics window rather than assuming a particular host speed.
            args = [binaries / "fake_phone", "--port", port, "--h264", sample,
                    "--test-view-areas", "--fps", "60", "--loop", "--seconds", "20",
                    "--hold-ms", "0"]
            if not timed:
                args.append("--no-video-pts")
            with phone.open("wb") as out, sp.Popen(
                args, stdin=sp.PIPE, stdout=out, stderr=sp.STDOUT,
            ) as child:
                wait_for(phone, "starting stream: 60 fps")
                first = wait_for(server, RATES, before + 1)
                check_rates(first, enabled, timed)
                if drag:
                    # Wait for a complete frame before touching. Keep contact
                    # across a stats boundary so the fast path is observable.
                    send(rx.stdin, "down 480 270\nmove 960 540\n")
                    wait_for(phone, HID, 2)
                    second = wait_for(server, RATES, before + 2)
                    stats = check_rates(second, enabled, timed)
                    assert int(stats["touch_fast"]) > 0, second
                    send(rx.stdin, "up 960 540\n")
                    wait_for(phone, HID, 3)
                    assert re.findall(HID, phone.read_text()) == [
                        ("down(480,270)", "up(0,0)"),
                        ("down(960,540)", "up(0,0)"),
                        ("up(960,540)", "up(0,0)"),
                    ], phone.read_text()
                send(child.stdin, "q")
                assert child.wait(timeout=5) == 0, phone.read_text()
            wait_for(server, "video decoded=", number)
            wait_for(server, r"Screen read [^\n]*tail=1 [^\n]+\n", number)
            check_timing(server.read_text()[len(prefix):], timed)

        session(1, timed=True, drag=enabled)
        if enabled:
            # Reuse the receiver but omit PTS on the second connection.
            session(2, timed=False)
        rx.stdin.close()
        assert rx.wait(timeout=5) == 0, server.read_text()


def check_rates(line, enabled, timed):
    stats = fields(line)
    assert float(line.split()[2].removesuffix("s")) >= 2, line
    assert float(stats["submitted_fps"]) > 0 and float(stats["decoded_fps"]) > 0, line
    assert int(stats["decoder_ahead"]) >= 0, line
    assert stats["clock"] == ("software" if enabled else "off"), line
    mean, maximum = float(stats["mean_wait_ms"]), float(stats["max_wait_ms"])
    assert 0 <= mean <= maximum, line
    if enabled:
        assert (int(stats["pts_frames"]) > 0) == timed, line
    else:
        assert int(stats["paced_frames"]) == 0 and maximum == 0, line
    print(line.strip())
    return stats


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as tmp:
        for enabled in (True, False):
            exercise(Path(sys.argv[1]), sys.argv[2], Path(tmp), enabled)
    print("PASS native video pacing with 60 fps, drag, reconnect without PTS and pacing off")
