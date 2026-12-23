"""Exercise media and concurrent prompts in the loopback receiver without a sound card or X11.

python3 test_allplay_audio.py /dir/of/binaries sample.h264 tone.aac

Use the two-second 30 fps video and 48 kHz stereo tone from test_allplay_native.sh.
"""
import argparse
import os
from pathlib import Path
import re
import struct
import subprocess as sp
import tempfile
import time
import wave


def wait_log(receiver, log, pattern):
    deadline = time.monotonic() + 5
    while receiver.poll() is None and time.monotonic() < deadline:
        match = re.search(pattern, log.read_text(errors="replace"))
        if match:
            return match
        time.sleep(0.02)
    raise AssertionError(f"Missing {pattern!r}\n{log.read_text(errors='replace')}")


def check_wav(path, packets):
    with wave.open(str(path), "rb") as wav:
        assert (wav.getnchannels(), wav.getsampwidth(), wav.getframerate()) == (2, 2, 48000)
        frames = wav.getnframes()
        # A pause can discard the buffered tail. Allow up to 200 ms in this 1 s clip.
        assert 0 <= packets * 1024 - frames <= 9600 and frames > 0, (frames, packets)
        data = wav.readframes(frames)
    assert len(data) == frames * 4
    left, right = zip(*struct.iter_unpack("<hh", data))
    for channel in (left, right):
        assert min(channel) < -100 and max(channel) > 100, "Missing tone on one channel"
    print(f"OK: {frames} stereo S16_LE frames at 48 kHz, both channels active")
    return data


def check_prompt(path):
    with wave.open(str(path), "rb") as wav:
        assert (wav.getnchannels(), wav.getsampwidth(), wav.getframerate()) == (1, 2, 48000)
        # 48 packets of 240 stereo samples each, averaged from +/-4096 and +/-12288.
        assert wav.getnframes() == 48 * 240, wav.getnframes()
        period = struct.pack("<h", 8192) * 24 + struct.pack("<h", -8192) * 24
        assert wav.readframes(wav.getnframes()) == period * 240, "Incorrect prompt downmix"


def run(args, tmp, device, prompt=False, prompt_device="app_out_announcement"):
    # This replaces the entire ALSA configuration. No default or hardware PCM exists.
    conf = tmp / "asound.conf"
    output = tmp / "output.wav"
    announcement = tmp / "prompt.wav"
    conf.write_text(f'''
pcm.null {{ type null }}
pcm.mediaserver {{
    type file
    slave.pcm "null"
    file "{output}"
    format "wav"
}}
pcm.app_out_announcement {{
    type file
    slave.pcm "null"
    file "{announcement}"
    format "wav"
}}
''')
    env = dict(os.environ, ALSA_CONFIG_PATH=str(conf), ALLPLAY_AUDIO_DEVICE=device,
               ALLPLAY_PROMPT_DEVICE=prompt_device)
    log = tmp / "receiver.log"
    with log.open("wb") as stream, sp.Popen(
            [args.binaries / "allplay-loopback"], stdin=sp.PIPE, stdout=sp.DEVNULL,
            stderr=stream, env=env) as receiver:
        try:
            port = wait_log(receiver, log, r"Receiver ready: .*port=(\d+)")[1]
            phone = sp.run([args.binaries / "fake_phone", "--port", port, "--fps", "30",
                            "--h264", args.video, "--aac", args.audio, "--no-touch",
                            "--teardown-audio", "--hold-ms", "0"] + (["--test-prompt"] if prompt else []),
                           stdin=sp.DEVNULL,
                           stdout=sp.PIPE, stderr=sp.STDOUT, text=True, timeout=15)
            assert phone.returncode == 0, (phone.stdout, log.read_text(errors="replace"))
            paused = int(re.search(r"audio TEARDOWN OK after (\d+) frames", phone.stdout)[1])
            if prompt:
                ended = int(re.search(r"prompt TEARDOWN OK after (\d+) frames", phone.stdout)[1])
                assert 0 < ended < paused, phone.stdout
            sent = int(re.search(r"streaming finished: (\d+) frames", phone.stdout)[1])
            packets = int(re.search(r"audio streaming finished: (\d+) AAC", phone.stdout)[1])
            video = wait_log(receiver, log, r"video decoded=(\d+) written=(\d+)")
            assert 0 < paused < sent == int(video[1]) and int(video[2]) > 0, video.groups()
            assert packets > 0 and receiver.poll() is None
        finally:
            receiver.stdin.close()
            try:
                receiver.wait(timeout=5)
            except sp.TimeoutExpired:
                receiver.kill()
                raise
    report = log.read_text(errors="replace")
    assert receiver.returncode == 0, report
    dedicated = prompt and prompt_device == "app_out_announcement"
    assert announcement.is_file() == dedicated, report
    if dedicated:
        check_prompt(announcement)
    elif prompt:
        # Both streams use separate handles on the null device. Writing both
        # into the same ALSA file would overwrite one of the two recordings.
        assert report.count(f"alternate audio fallback device={device}") == 1, report
        assert report.count(f"playback opened device={device} rate=48000 channels=2") == 2, report
        assert f"playback stopped device={device} frames_written=11520 dropped=0" in report, report
        assert "stream=alternate peak=12288" in report, report
    media = None
    if device == "mediaserver":
        assert output.is_file(), report
        media = check_wav(output, packets)
    else:
        assert device in report and not output.exists(), report
    print(f"OK: {device}, audio paused at frame {paused}, video decoded {sent}/{sent}")
    return media


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binaries", type=Path)
    parser.add_argument("video", type=Path)
    parser.add_argument("audio", type=Path)
    args = parser.parse_args()
    if not __debug__ or os.geteuid() == 0:
        parser.error("Run as a non-root user with Python assertions enabled")
    with tempfile.TemporaryDirectory() as tmp:
        baseline = run(args, Path(tmp), "mediaserver")
    with tempfile.TemporaryDirectory() as tmp:
        parallel = run(args, Path(tmp), "mediaserver", prompt=True)
    # Compare through the prompt and past its TEARDOWN, allowing the usual pause tail.
    common = min(len(baseline), len(parallel))
    assert common >= 36000 * 4 and baseline[:common] == parallel[:common], "Media changed during prompt"
    print("OK: mono prompt, stereo media unchanged during and after prompt")
    with tempfile.TemporaryDirectory() as tmp:
        run(args, Path(tmp), "allplay_missing_pcm", prompt=True)
    with tempfile.TemporaryDirectory() as tmp:
        run(args, Path(tmp), "null", prompt=True, prompt_device="allplay_missing_prompt")
    print("OK: independent prompt on media failure, stereo fallback on prompt failure")
