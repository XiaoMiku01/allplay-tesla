#!/bin/sh
# Restart only the native QtCar receiver-only supervisor, with the PipeWire client
# environment inherited by each replacement source. No global group changes.
set -eu
# timeout/nohup use the exported environment rather than the shell's lookup
# path; make sure /sbin (chpst) is explicitly present.
PATH=/sbin:/usr/sbin:/bin:/usr/bin${PATH:+:$PATH}
export PATH
base=/tmp/allplay-tesla
cd "$base/bin"
[ "$(id -u)" = 0 ] || exit 1

# Publish a fresh, private log before the USB worker starts. Keep tee on its
# original inode even if another restart replaces the public path.
publish_log() {
    fd=/proc/self/fd/3
    [ -d /proc/self/fd ] || fd=/dev/fd/3
    mv -f "$dir/log" "$log" || return 1
    # Drain the pipe even if tee cannot write the log. The reader owns cleanup,
    # so an inherited descriptor can never hold up script exit.
    (tee -a "$fd" || cat; rm -r "$dir") <"$dir/output" &
}
start_log() {
    log=$base/restart_media.log
    [ ! -d "$log" ] && [ ! -L "$log" ] && command -v tee >/dev/null || return 0
    dir=$(mktemp -d "$base/.restart_media.XXXXXX" 2>/dev/null) || return 0
    if (umask 077; : >"$dir/log") && mkfifo "$dir/output" &&
        publish_log 3>>"$dir/log"; then
        exec >"$dir/output" 2>&1
        trap 'status=$?; echo "restart_media exit=$status"; exit "$status"' EXIT
    else
        rm -r "$dir" || :
    fi
}
start_log
# Keep diagnostics available even when the rest of the release cannot start.
echo "Starting AllPlay USB diagnostics"
./allplay-usb --background || echo "WARNING: USB diagnostics failed to start" >&2

# Restore the PPID-1 whitelist in the factory runmode helper. The helper kills
# every PPID-1 process it does not recognize at runlevel changes; after a
# reboot its in-memory bind mount is gone, so patch orphaned_pids() here on
# every deployment. Optional arguments are extra process names as shown by ps comm.
patch_runmode_helper() (
    LC_ALL=C
    filter='($2 !~ /^(allplay-rootd|carplay-supervi|carplay-view|carplay-allplay)$/)'
    for name in "$@"; do
        case "$name" in
            ''|*[!A-Za-z0-9_.+-]*)
                printf 'Invalid whitelist process name: %s\n' "$name" >&2
                exit 2 ;;
        esac
        filter="$filter && \$2 != \"$name\""
    done
    extended="$filter"' && $2 != "'
    filter="$filter"' {print $1; found=1} END {exit !found}'

    helper=${ALLPLAY_RUNMODE_HELPER:-/sbin/runmode_helper}
    [ -f "$helper" ] || {
        echo "WARNING: $helper missing; PPID-1 whitelist not applied" >&2
        return 0
    }
    # An existing installation can have additional local exceptions. An
    # update that already has every requested entry must leave them intact.
    if grep -Fq -e "$filter" -e "$extended" "$helper"; then
        echo "runmode_helper: AllPlay whitelist already present"
        return 0
    fi
    # The current helper may still be bound to a previous temporary file.
    tmp=$(mktemp /tmp/runmode_helper.XXXXXX) || return 0
    trap 'rm -f "$tmp"' EXIT
    awk -v filter="$filter" '
        /^orphaned_pids \(\)/ {
            print
            print "{ "
            print "    ps --ppid 1 -o pid=,comm= | grep -v runsvdir | awk \047" filter "\047"
            print "}"
            skip = 1
            next
        }
        skip && /^}/ { skip = 0; next }
        skip { next }
        { print }
    ' "$helper" > "$tmp" || return 0
    if ! grep -Fq "$filter" "$tmp"; then
        echo "WARNING: could not patch orphaned_pids() in $helper" >&2
        return 0
    fi
    chmod 755 "$tmp"
    if mountpoint -q "$helper" 2>/dev/null; then
        cat "$tmp" > "$helper" || {
            echo "WARNING: could not update $helper" >&2
            return 0
        }
    else
        mount --bind "$tmp" "$helper" || {
            echo "WARNING: could not bind-mount $helper" >&2
            return 0
        }
    fi
    echo "runmode_helper: installed AllPlay whitelist in orphaned_pids()"
)
# The USB task is already running even when media preflight fails.
patch_runmode_helper allplay-usb "$@"

for program in carplay-allplay carplay-view carplay-supervisor allplay-rootd; do
    [ -x "./$program" ] || { echo "Missing or non-executable $program" >&2; exit 1; }
done
# A release copied or extracted on a build host can carry that host's uid.
# Rootd copies this tree into the AppBox overlay and expects it root-owned,
# while the receiver runs as tesla and creates its state in phone-state/.
chown -R 0:0 "$base"
state_dir=$base/phone-state
mkdir -p "$state_dir"
chown -R tesla:tesla "$state_dir"
chmod 700 "$state_dir"
export PIPEWIRE_RUNTIME_DIR=/var/run/pipewire PIPEWIRE_CONFIG_NAME=client.conf
user=tesla:tesla:pipewire:audio
# Verify access before interrupting an existing session.
timeout 4 /sbin/chpst -u "$user" /usr/bin/pw-cli ls Node | grep -F 'node.name = "mediaserver"' >/dev/null ||
    { echo "No accessible PipeWire mediaserver sink" >&2; exit 1; }
timeout 4 /sbin/chpst -u "$user" /usr/bin/audioctl stream-dump | grep -qx 'ok' ||
    { echo "Cannot read native audiod stream state" >&2; exit 1; }

# Root-only settings backend: Bluetooth advertising and the car hotspot.
# carplay-view (tesla) sends to /run/allplay-rootd.sock.  It is deliberately
# left running after this script exits, so add its comm to the PPID-1 cleanup
# whitelist used by runmode_helper.
rootd_pid=$(pgrep -x allplay-rootd 2>/dev/null | head -1 || :)
if [ -n "$rootd_pid" ]; then
    [ "$(readlink "/proc/$rootd_pid/exe")" = "$base/bin/allplay-rootd" ] || exit 1
    kill -TERM "$rootd_pid"
    n=0
    while kill -0 "$rootd_pid" 2>/dev/null; do
        n=$((n+1))
        [ "$n" -lt 50 ] || { echo "allplay-rootd did not exit" >&2; exit 1; }
        sleep 0.1
    done
fi
rm -f /run/allplay-rootd.sock
ALLPLAY_BT_ADAPTER=front nohup ./allplay-rootd >>"$base/rootd.log" 2>&1 </dev/null &
rootd=$!
echo "$rootd" >"$base/rootd.pid"
n=0
while [ "$n" -lt 50 ] && kill -0 "$rootd" 2>/dev/null; do
    [ -S /run/allplay-rootd.sock ] && break
    sleep 0.1
    n=$((n+1))
done
[ -S /run/allplay-rootd.sock ] ||
    { echo "allplay-rootd failed. See $base/rootd.log" >&2; exit 1; }
echo "AllPlay rootd=$rootd"

old=$(pgrep -x carplay-allplay || :)
if [ -n "$old" ]; then
    [ "$(readlink "/proc/$old/exe")" = "$base/bin/carplay-allplay" ] || exit 1
    parent=$(awk '/^PPid:/{print $2}' "/proc/$old/status")
    [ "$(readlink "/proc/$parent/exe")" = "$base/bin/carplay-supervisor" ] || exit 1
    [ "$(tr '\000' ' ' <"/proc/$parent/cmdline")" = './carplay-supervisor --allplay --qtcar-native ' ] || exit 1
    kill -TERM "$parent"
    n=0
    while kill -0 "$parent" 2>/dev/null; do
        n=$((n+1))
        [ "$n" -lt 60 ] || { echo "Supervisor did not exit" >&2; exit 1; }
        sleep 0.1
    done
fi
# A supervisor between workers still owns the slot. Never create two.
for pid in $(pgrep -x carplay-supervi || :); do
    if [ "$(readlink "/proc/$pid/exe" 2>/dev/null || :)" = "$base/bin/carplay-supervisor" ]; then
        echo "AllPlay supervisor already running" >&2
        exit 1
    fi
done
nohup /sbin/chpst -u "$user" /usr/bin/env -i PATH=/bin:/sbin:/usr/bin:/usr/sbin \
    HOME=/home/tesla DISPLAY=:0.0 TMPDIR=/tmp PIPEWIRE_RUNTIME_DIR="$PIPEWIRE_RUNTIME_DIR" \
    PIPEWIRE_CONFIG_NAME="$PIPEWIRE_CONFIG_NAME" ALLPLAY_MIC="${ALLPLAY_MIC-on}" \
    ALLPLAY_PACING="${ALLPLAY_PACING-on}" \
    ./carplay-supervisor --allplay --qtcar-native \
    </dev/null >"$base/workers" 2>>"$base/supervisor.log" &
supervisor=$!
echo "$supervisor" >"$base/supervisor.pid"
n=0
while [ "$n" -lt 80 ] && kill -0 "$supervisor" 2>/dev/null; do
    sleep 0.1
    n=$((n+1))
    read -r rx view gen <"$base/workers" || continue
    [ "$rx" -gt 0 ] && [ "$view" -gt 0 ] || continue
    if [ "$(readlink "/proc/$rx/exe")" = "$base/bin/carplay-allplay" ] &&
        [ "$(readlink "/proc/$view/exe")" = "$base/bin/carplay-view" ] &&
        ss -ltn | grep -q ':7000 '; then
        echo "AllPlay supervisor=$supervisor source=$rx view=$view"
        exit 0
    fi
done
echo "AllPlay startup failed. See $base/supervisor.log" >&2
exit 1
