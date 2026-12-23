"""Check one export at a time using only a synthetic root and USB directory."""
import hashlib
import json
import os
from pathlib import Path
import struct
import subprocess
import sys
import tempfile


BINARIES = (
    "/usr/tesla/UI/lib/libQtCarGUI.so.1.0.0",
    "/usr/tesla/UI/lib/libQtCarUIFramework.so.1.0.0",
    "/usr/lib/libQtCore.so.4.8.7",
    "/lib/libc.so.6",
    "/usr/tesla/UI/bin/QtCar",
)
VERSIONS = {
    "/etc/customer-version": "2026.26.200.11",
    "/usr/tesla/UI/bin/customerVersion.txt": "2026.26.200.11-test",
    "/usr/tesla/UI/bin/version.txt": 'feature-2026.26.200-fsd-cn-test "lab"\\build',
}


def fixture(root):
    # Synthetic ELF64 headers followed by distinct data spanning multiple reads.
    header = struct.pack("<16sHHIQQQIHHHHHH", b"\x7fELF\x02\x01\x01", 3, 62, 1,
                         0, 0, 0, 0, 64, 56, 0, 64, 0, 0)
    (root / "proc").mkdir(parents=True)
    (root / "proc/cpuinfo").write_text("model name : Test CPU\n")
    files = {}
    for index, path in enumerate(BINARIES):
        src = root / path.lstrip("/")
        src.parent.mkdir(parents=True, exist_ok=True)
        files[src.name] = header + bytes([index]) * (262145 + index)
        src.write_bytes(files[src.name])
    for path, text in VERSIONS.items():
        src = root / path.lstrip("/")
        src.parent.mkdir(parents=True, exist_ok=True)
        src.write_text(text + "\n")
    (root / "usr/lib/libQtCore.so.4").symlink_to("libQtCore.so.4.8.7")
    (root / "usr/tesla/UI/lib/libQtCarGUI.so.1").symlink_to(BINARIES[0])
    (root / "usr/tesla/UI/lib/libQtCarUIFramework.so.1").symlink_to(Path(BINARIES[1]).name)
    return files


def verify(output, files, missing=None):
    manifest = json.loads((output / "manifest.json").read_text())
    assert manifest["complete"] is (missing is None), manifest
    system = manifest["system"]
    assert system["qt_version"] == "4.8.7" and system["build_region"] == "cn", system
    assert system["firmware_version"] == VERSIONS["/etc/customer-version"]
    for path, text in VERSIONS.items():
        assert system["version_files"][path] == text + "\n", system
    assert len(manifest["files"]) == len(files)
    expected = set()
    for item in manifest["files"]:
        assert Path(item["source"]).is_absolute(), item
        if item.get("error"):
            assert missing and missing in (item.get("name"), Path(item["source"]).name), item
            continue
        name = item["name"]
        data = files[name]
        dest = output / name
        assert not dest.is_symlink() and dest.read_bytes() == data, name
        digest = hashlib.sha256(data).hexdigest()
        assert item["size"] == len(data) and item["sha256"] == digest, item
        expected.add(f"{digest}  {name}")
    assert len(expected) == len(files) - int(missing is not None)
    sums = (output / "SHA256SUMS").read_text().splitlines()
    assert sorted(sums) == sorted(expected), sums


def exercise(program, tmp):
    root, usb = tmp / "firmware", tmp / "usb"
    usb.mkdir()
    files = fixture(root)
    output = usb / "allplay-debug"

    def export(*allowed):
        result = subprocess.run([program, root, usb], capture_output=True, timeout=15)
        assert result.returncode in allowed, (result.returncode, result.stderr)

    # A foreign directory on the drive must never redirect root's writes.
    other = tmp / "other"
    other.mkdir()
    output.symlink_to(other, target_is_directory=True)
    export(1)
    assert output.is_symlink() and not list(other.iterdir())
    output.unlink()

    # A missing component must not prevent exporting everything else.
    qtcar = root / BINARIES[-1].lstrip("/")
    qtcar.unlink()
    export(1)
    verify(output, files, missing=qtcar.name)
    # Require dereferencing even a source without a versioned soname alias.
    real = qtcar.parent / "release" / qtcar.name
    real.parent.mkdir()
    real.write_bytes(files[qtcar.name])
    qtcar.symlink_to("release/QtCar")
    export(0)
    verify(output, files)

    def stamps():
        result = {}
        for name in files:
            st = (output / name).stat()
            result[name] = st.st_ino, st.st_mtime_ns
        return result

    previous = stamps()
    export(0)
    assert stamps() == previous, "unchanged binaries were rewritten"
    # An old complete marker must never describe a partially replaced set.
    files["QtCar"] += b"new firmware"
    real.write_bytes(files["QtCar"])
    interrupted = subprocess.run([program, root, usb], timeout=15,
                                 env=dict(os.environ, USB_TEST_INTERRUPT="1"))
    assert interrupted.returncode == 42 and not (output / "manifest.json").exists()
    export(0)
    verify(output, files)
    # A size-only check would miss this corruption.
    with (output / qtcar.name).open("r+b") as fp:
        fp.seek(-1, 2)
        fp.write(b"X")
    export(0)
    verify(output, files)

    # Refusing a conflicting symlink or atomically replacing it is fine.
    sentinel = other / "sentinel"
    sentinel.write_bytes(b"keep")
    for name in (qtcar.name, "SHA256SUMS", "manifest.json"):
        dest = output / name
        dest.unlink()
        dest.symlink_to(sentinel)
        export(0, 1)
        assert sentinel.read_bytes() == b"keep", name
        if dest.is_symlink():
            dest.unlink()
        export(0)
        verify(output, files)
    print("PASS USB export, partial recovery, SHA-256, unchanged files and symlink safety")


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as directory:
        exercise(Path(sys.argv[1]).resolve(), Path(directory))
