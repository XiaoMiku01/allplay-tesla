"""Exercise repeated packaging using only dummy files in a temporary tree."""
import os
from pathlib import Path
import shutil
import stat
import subprocess
import sys
import tempfile


cmake = sys.argv[1]
script = Path(__file__).resolve().parents[1] / "cmake" / "InstallIdentity.cmake"
with tempfile.TemporaryDirectory() as tmp:
    root = Path(tmp)
    (root / "cmake").mkdir()
    shutil.copy(script, root / "cmake")
    (root / "CMakeLists.txt").write_text(
        'cmake_minimum_required(VERSION 3.16)\nproject(test NONE)\n'
        'install(SCRIPT "${CMAKE_CURRENT_LIST_DIR}/cmake/InstallIdentity.cmake")\n')
    subprocess.run([cmake, "-S", ".", "-B", "build"], cwd=root, check=True)
    package = root / "package"
    source = root / "identity"
    output = package / "identity"
    key = source / "identity.pk8"
    cert = source / "certificate.p7b"

    def install(prefix=package, destdir="", fail=False, skip=False):
        result = subprocess.run([cmake, "--install", "build", "--prefix", prefix],
                                cwd=root, env=dict(os.environ, DESTDIR=str(destdir),
                                                   ALLPLAY_SKIP_IDENTITY=str(int(skip))),
                                text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        assert bool(result.returncode) == fail, result.stdout

    def check(path, expected):
        assert {p.name: p.read_text() for p in path.glob("*")} == expected
        for name in (key.name, cert.name):
            if name in expected:
                assert stat.S_IMODE((path / name).stat().st_mode) == 0o600

    install()
    check(output, {})
    source.mkdir()
    key.write_text("key")
    install()
    check(output, {})
    cert.write_text("cert")
    pair = {key.name: "key", cert.name: "cert"}
    install()
    check(output, pair)
    install(skip=True)
    check(output, {})
    assert key.read_text() == "key" and cert.read_text() == "cert"
    interrupted = output / ".mfi-stage-interrupted"
    interrupted.mkdir()
    install(skip=True, fail=True)
    interrupted.rmdir()
    install()
    check(output, pair)
    # An invalid source must not clear an existing package.
    cert.rename(source / "saved")
    cert.symlink_to(source / "saved")
    install(fail=True)
    check(output, pair)
    cert.unlink()
    (source / "saved").rename(cert)

    # Stage a separate package, then omit files there without touching the first.
    staged = root / "staging"
    install("/app", staged)
    check(staged / "app/identity", pair)
    key.unlink()
    install("/app", staged)
    check(staged / "app/identity", {})
    check(output, pair)
    (output / "unrelated").write_text("keep")
    install()
    check(output, {"unrelated": "keep"})

    # Protect the inputs when the target aliases the source, including symlinks.
    install(root, fail=True)
    install(root, fail=True, skip=True)
    alias = root / "alias"
    alias.mkdir()
    (alias / "identity").symlink_to(source, target_is_directory=True)
    install(alias, fail=True)
    (output / cert.name).symlink_to(cert)
    install(fail=True)
    key.write_text("key")
    install(fail=True)
    assert cert.read_text() == "cert" and (output / cert.name).is_symlink()
