"""Build a three-second, 60 Hz H.264 or HEVC test clip for test-native-video.

The file holds an avcC or hvcC record followed by Annex B access units,
each preceded by a big-endian 32-bit length. Pass the same --wide and --hevc
options to the generator and test-native-video. No phone data is needed.
"""
import argparse
from pathlib import Path
import re
import struct
import subprocess


def hevc_config(video):
    # Let FFmpeg build the hvcC record from the actual VPS, SPS and PPS,
    # including the profile, level and temporal fields for this exact clip.
    mp4 = subprocess.check_output([
        "ffmpeg", "-loglevel", "error", "-nostdin", "-f", "hevc", "-i", "-",
        "-c:v", "copy", "-tag:v", "hvc1", "-movflags", "empty_moov+frag_keyframe",
        "-f", "mp4", "-"], input=video)
    start = mp4.index(b"hvcC", 4, mp4.index(b"mdat")) - 4
    length, = struct.unpack_from(">I", mp4, start)
    if length < 8 + 23 or start + length > len(mp4):
        raise ValueError("Invalid HEVC configuration box")
    return mp4[start + 8:start + length]


def generate(wide=False, hevc=False):
    size = "1920x1080" if wide else "1180x1020"
    codec = "hevc" if hevc else "h264"
    encoder = "x265" if hevc else "x264"
    params = "aud=1:open-gop=0:info=0:log-level=error" if hevc else "aud=1"
    video = subprocess.check_output([
        "ffmpeg", "-loglevel", "error", "-nostdin", "-f", "lavfi", "-i",
        f"testsrc2=size={size}:rate=60", "-frames:v", "180", "-c:v", "lib" + encoder,
        "-preset", "veryfast", "-b:v", "8M", "-pix_fmt", "yuv420p", "-g", "60",
        "-bf", "0", f"-{encoder}-params", params, "-f", codec, "-"])
    units = [u for u in re.split(b"\x00\x00\x00?\x01", video) if u]
    if hevc:
        config = hevc_config(video)
        delimiter, parameter_sets = 35, (32, 33, 34)
    else:
        delimiter, parameter_sets = 9, (7, 8)
        sps, pps = (next(u for u in units if (u[0] & 31) == kind) for kind in parameter_sets)
        config = (b"\x01" + sps[1:4] + b"\xff\xe1" + struct.pack(">H", len(sps)) + sps +
                  b"\x01" + struct.pack(">H", len(pps)) + pps)
    frames = []
    for unit in units:
        kind = (unit[0] >> 1) & 63 if hevc else unit[0] & 31
        if kind == delimiter:
            frames.append(bytearray())
        if kind not in parameter_sets:
            frames[-1].extend(b"\x00\x00\x00\x01" + unit)
    if len(frames) != 180:
        raise ValueError("Expected one access unit delimiter per frame")
    return b"".join(struct.pack(">I", len(chunk)) + chunk for chunk in [config, *frames])


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--wide", action="store_true", help="generate 1920x1080 instead of 1180x1020")
    parser.add_argument("--hevc", action="store_true", help="encode HEVC Main with libx265")
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    args.output.write_bytes(generate(args.wide, args.hevc))
