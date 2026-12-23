"""Build a three-second, 60 Hz H.264 test clip for test-native-video.

The test file holds an AVC configuration record followed by Annex B access
units, each preceded by a big-endian 32-bit length. Use --wide in both this
generator and test-native-video for 1920x1080. No phone data is needed.
"""
import argparse
from pathlib import Path
import re
import struct
import subprocess


def generate(wide=False):
    size = "1920x1080" if wide else "1180x1020"
    video = subprocess.check_output([
        "ffmpeg", "-loglevel", "error", "-nostdin", "-f", "lavfi", "-i",
        f"testsrc2=size={size}:rate=60", "-frames:v", "180", "-c:v", "libx264",
        "-preset", "veryfast", "-b:v", "8M", "-pix_fmt", "yuv420p", "-g", "60",
        "-bf", "0", "-x264-params", "aud=1", "-f", "h264", "-"])
    units = [u for u in re.split(b"\x00\x00\x00?\x01", video) if u]
    sps, pps = (next(u for u in units if (u[0] & 31) == kind) for kind in (7, 8))
    avcc = (b"\x01" + sps[1:4] + b"\xff\xe1" + struct.pack(">H", len(sps)) + sps +
            b"\x01" + struct.pack(">H", len(pps)) + pps)
    frames = []
    for unit in units:
        kind = unit[0] & 31
        if kind == 9:
            frames.append(bytearray())
        if kind not in (7, 8):
            frames[-1].extend(b"\x00\x00\x00\x01" + unit)
    if len(frames) != 180:
        raise ValueError("Expected one access unit delimiter per frame")
    return b"".join(struct.pack(">I", len(chunk)) + chunk for chunk in [avcc, *frames])


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--wide", action="store_true", help="generate 1920x1080 instead of 1180x1020")
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    args.output.write_bytes(generate(args.wide))
