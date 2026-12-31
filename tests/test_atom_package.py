"""Execute the ATOM transaction in a temporary directory with a fake service."""
import hashlib
import os
from pathlib import Path
import subprocess
import sys
from tempfile import TemporaryDirectory

script = Path(sys.argv[1])
source = script.read_text()
subprocess.run(["sh", "-n", script], check=True)
start = source.index("# Included only in the generated MCU2")
end = source.index("\natom_prepare\n", start) + len("\natom_prepare\n")
assert end < source.index('mkdir -p "$service"')
assert source.index('sv -w 35 stop "$service"') < source.index("\natom_apply\n") < source.index('sv -w 10 start')
assert source.index("sv restart qtcar") < source.index("\n    atom_commit\n") < source.index("AllPlay service=")

factory = "ALLOW {\n    fcntl { cmd == F_GETFD || cmd == F_SETFL },\n}\n"
expected = "ALLOW {\n    fcntl { cmd == F_GETFD || cmd == F_SETFL || cmd == F_GETFL },\n    dup,\n}\n"
intel = "vendor_id : GenuineIntel\nmodel name : Intel(R) Atom(TM) Processor A3950 @ 1.60GHz\n"
code = (source[start:end].replace("/run/allplay-atom", "run")
        .replace("/etc/kafel/bsa_server.kafel", "factory")
        .replace("/var/run/bsa_server/bt-daemon-socket", "socket")
        .replace("/proc/cpuinfo", "cpu").replace("/bin/minijail0", "validate")
        .replace("[ -S ", "[ -f ").replace("$base/bin/allplay-rootd", "rootd")
        .replace("7d618879bd09a1b7cfaf24b1a1672387ab37b66690adeec73b1fb35402aa184d",
                 hashlib.sha256(factory.encode()).hexdigest()))
mocks = """
set -eu
diagnostics=0
mountinfo=mounts
fail() { echo "$*" >&2; exit 1; }
allow_exec() { :; }
rootd() {
    [ "$1" != "$broken" ] || return 1
    if [ "$1" = --check-bluetooth ]; then [ "$atom_policy" -ef "$atom_active" ]; fi
}
sleep() { :; }
stat() {
    if [ "$2" = '%u:%a' ]; then echo 0:700; else command stat "$@"; fi
}
validate() { [ "$broken" != validate ]; }
mount() {
    [ "$broken" != mount ] || return 1
    [ "$1" = --bind ] && [ "$3" = factory ] || exit 3
    mv "$3" backup && ln "$2" "$3"
}
umount() {
    [ "$1" = factory ] || exit 3
    mv backup "$1"
}
sv() {
    [ "$*" = '-w 15 restart bsa_server' ] || exit 3
    if atom_owned; then
        echo modified >> restarts
        [ "$broken" != restart ] || return 1
        [ "$broken" != stale ] || return 0
    else
        echo factory >> restarts
    fi
    touch socket.new && mv socket.new socket
}
"""
steps = """
atom_apply
[ "$broken" != startup ] || exit 5
if [ "$broken" = commit ]; then broken=--check-bluetooth; fi
atom_commit
"""


def upgrade(mode="", error="", success=True):
    env = dict(PATH="/usr/bin:/bin", ALLPLAY_ATOM_BSA=mode, broken=error)
    result = subprocess.run(["sh", "-ec", mocks + code + steps], env=env, capture_output=True, text=True)
    assert (result.returncode == 0) == success, (mode, error, result)


with TemporaryDirectory() as directory:
    os.chdir(directory)
    Path("socket").touch()
    Path("mounts").touch()
    cpu, policy, log = Path("cpu"), Path("factory"), Path("restarts")
    active = Path("run/active.kafel")
    cpu.write_text("vendor_id : AuthenticAMD\nmodel name : AMD Ryzen\n")
    policy.write_text(factory)
    upgrade("on", success=False)
    assert not Path("run").exists()
    cpu.write_text(intel)
    upgrade()
    upgrade("off")
    upgrade("invalid", success=False)
    policy.write_text("unknown")
    upgrade("on", success=False)
    assert policy.read_text() == "unknown"
    policy.write_text(factory)
    for fault in ["--atom-platform", "--atom-firmware", "--atom-health", "validate", "mount"]:
        upgrade("on", fault, False)
        assert policy.read_text() == factory and not active.exists() and not log.exists()
        assert not Path("run/service.kafel").exists()
    for fault in ["restart", "stale", "--check-bluetooth", "startup", "commit"]:
        upgrade("on", fault, False)
        assert policy.read_text() == factory and not active.exists()
        assert log.read_text() == "modified\nfactory\n"
        log.unlink()
    upgrade("on")
    upgrade("on")
    upgrade()
    assert policy.read_text() == expected and active.samefile(policy)
    assert log.read_text() == "modified\n"
    upgrade("off", "--atom-firmware")
    assert log.read_text() == "modified\nfactory\n"
    assert policy.read_text() == factory and not active.exists()
