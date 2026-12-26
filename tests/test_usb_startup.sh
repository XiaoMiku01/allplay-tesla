#!/bin/sh
# Exercise the real preflight in isolation, even on hosts running tests as root.
set -eu
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
mkdir "$tmp/bin" "$tmp/tools"
for tool in grep setsid flock mktemp mv rm cat sleep; do
    ln -s "$(command -v "$tool")" "$tmp/tools/$tool"
done

cat >"$tmp/bin/allplay-usb" <<'STUB'
#!/bin/sh
printf '%s %s\n' "${0##*/}" "$*" >>"$sandbox/events"
if [ "$require_log" = yes ] && [ ! -f "$sandbox/restart_media.log" ]; then
    echo "log not published before USB startup" >>"$sandbox/events"
fi
echo "USB stdout $failure"
echo "USB stderr $failure" >&2
STUB
chmod +x "$tmp/bin/allplay-usb"

cat >"$tmp/restart" <<'STUB'
id() { echo 0; }
chown() { :; }
chmod() { :; }
mkdir() { :; }
forbidden() { echo "unexpected $*" >>"$sandbox/events"; exit 99; }
patch_runmode_helper() { echo "keep $*" >>"$sandbox/events"; }
kill() { forbidden kill "$@"; }
pgrep() { forbidden pgrep "$@"; }
pkill() { forbidden pkill "$@"; }
killall() { forbidden killall "$@"; }
timeout() {
    # Intercept the entire chpst command without running it or switching users.
    tool=${5##*/}
    echo "$tool" >>"$sandbox/events"
    [ "$tool" != "$failure" ] || return 1
    case "$tool" in
        pw-cli) echo 'node.name = "mediaserver"' ;;
        audioctl) echo ok ;;
        *) forbidden "$@" ;;
    esac
}
STUB
# Keep the normal file checks and pipelines. Never include the live restart
# sequence, and fail explicitly if the preflight allows it to run.
sed -e 's|^PATH=.*|PATH="$sandbox/tools"|' -e 's|^base=.*|base="$sandbox"|' \
    -e '/^patch_runmode_helper()/,/^)/d' -e '/^# Root-only settings backend/,$d' "$1" >>"$tmp/restart"
cat >>"$tmp/restart" <<'STUB'
[ "$failure" = disconnect ] || forbidden restart
echo "preflight ready"
n=0
while [ ! -f "$sandbox/continue" ]; do
    n=$((n + 1))
    [ "$n" -lt 100 ] || exit 98
    sleep 0.1
done
echo "restart complete"
STUB

check_failure() {
    : >"$tmp/events"
    status=0
    # Bound the wait so an inherited output pipe cannot hang CI.
    python3 - "$tmp" "$1" "${4:-yes}" >"$tmp/log" <<'PY' || status=$?
import subprocess
import sys

base, failure, require_log = sys.argv[1:]
env = dict(sandbox=base, failure=failure, require_log=require_log, PATH=base + "/tools")
result = subprocess.run(["/bin/sh", base + "/restart"], timeout=5,
                        env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
sys.stdout.buffer.write(result.stdout)
sys.exit(result.returncode)
PY
    if [ "$status" != 1 ] || [ "$(cat "$tmp/events")" != "$2" ]; then
        echo "Unexpected startup for $1 (exit $status)" >&2
        cat "$tmp/events" "$tmp/log" >&2
        exit 1
    fi
    grep -Fx "USB stdout $1" "$tmp/log" >/dev/null
    grep -Fx "USB stderr $1" "$tmp/log" >/dev/null
    grep -Fx "$3" "$tmp/log" >/dev/null
    if [ "${4:-}" != no-log ]; then
        grep -Fx "restart_media exit=1" "$tmp/log" >/dev/null
        cmp "$tmp/log" "$tmp/restart_media.log"
    fi
}

usb='allplay-usb --background
keep allplay-usb'
workers='carplay-allplay carplay-view carplay-supervisor allplay-rootd'
for name in $workers; do
    ln -s allplay-usb "$tmp/bin/$name"
done
for name in $workers; do
    mv "$tmp/bin/$name" "$tmp/missing"
    check_failure "missing-$name" "$usb" "Missing or non-executable $name"
    mv "$tmp/missing" "$tmp/bin/$name"
done
check_failure pw-cli "$usb
pw-cli" "No accessible PipeWire mediaserver sink"
check_failure audioctl "$usb
pw-cli
audioctl" "Cannot read native audiod stream state"

# A conflicting log path must not change startup or overwrite another file.
mv "$tmp/restart_media.log" "$tmp/previous"
ln -s previous "$tmp/restart_media.log"
cp "$tmp/previous" "$tmp/saved"
check_failure pw-cli "$usb
pw-cli" "No accessible PipeWire mediaserver sink" no-log
cmp "$tmp/previous" "$tmp/saved"

# Disconnect after handoff, with the simulated restart paused until the whole
# calling process group is gone. No real services or network are involved.
rm "$tmp/restart_media.log"
python3 - "$tmp" <<'PY'
import os
from pathlib import Path
import signal
import subprocess
import sys
import time

base = Path(sys.argv[1])
log = base / "restart_media.log"
env = dict(sandbox=str(base), failure="disconnect", require_log="yes", PATH=str(base / "tools"))
args = ["/bin/sh", "./restart", "extra"]

def logged(text):
    for _ in range(100):
        if log.is_file() and text in log.read_text():
            return
        time.sleep(0.04)
    raise AssertionError(text)

with subprocess.Popen(args, cwd=base, env=env, start_new_session=True,
                      stdout=subprocess.PIPE, stderr=subprocess.STDOUT) as caller:
    logged("preflight ready")
    assert log.stat().st_mode & 0o777 == 0o600
    assert "keep allplay-usb extra" in (base / "events").read_text()
    os.killpg(caller.pid, signal.SIGHUP)
    caller.communicate(timeout=3)
    assert caller.returncode == -signal.SIGHUP
    duplicate = subprocess.run(args, cwd=base, env=env, timeout=3, capture_output=True)
    assert duplicate.returncode == 75 and b"already in progress" in duplicate.stderr
    assert "preflight ready" in log.read_text()
    (base / "continue").touch()
    logged("restart complete\nrestart_media exit=0\n")

# The next invocation can start normally and returns the worker's result.
result = subprocess.run(args, cwd=base, env=env, timeout=5, capture_output=True, check=True)
assert result.stdout == log.read_bytes() and result.stdout.endswith(b"restart_media exit=0\n")
assert not list(base.glob(".restart_media.*"))
PY
echo 'PASS USB startup priority, session preservation and restart logs'
