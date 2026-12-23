#!/bin/sh
# Exercise the real preflight in isolation, even on hosts running tests as root.
set -eu
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
mkdir "$tmp/bin" "$tmp/tools"
for tool in grep tee mktemp mkfifo mv rm cat; do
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
echo 'forbidden restart' >>"$tmp/restart"

check_failure() {
    : >"$tmp/events"
    status=0
    # Capture through a pipe to wait for the log reader to finish. Bound the
    # wait so a stuck FIFO or a leaked writer fails instead of hanging CI.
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

# Missing FIFO support and a conflicting log path must not change startup.
mv "$tmp/restart_media.log" "$tmp/previous"
mv "$tmp/tools/mkfifo" "$tmp/mkfifo"
check_failure pw-cli "$usb
pw-cli" "No accessible PipeWire mediaserver sink" no-log
mv "$tmp/mkfifo" "$tmp/tools/mkfifo"
ln -s previous "$tmp/restart_media.log"
cp "$tmp/previous" "$tmp/saved"
check_failure pw-cli "$usb
pw-cli" "No accessible PipeWire mediaserver sink" no-log
cmp "$tmp/previous" "$tmp/saved"
echo 'PASS USB startup priority, session preservation and restart logs'
