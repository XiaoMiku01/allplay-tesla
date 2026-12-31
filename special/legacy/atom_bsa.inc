# Included only in the generated MCU2 full-package script, under its lock.
# Keep the service sandbox in force. The DG transport needs to read file
# status flags and duplicate a descriptor. Pin both firmware and input policy.
atom_dir=/run/allplay-atom
atom_policy=/etc/kafel/bsa_server.kafel
atom_socket=/var/run/bsa_server/bt-daemon-socket
atom_rootd=$base/bin/allplay-rootd
atom_original=7d618879bd09a1b7cfaf24b1a1672387ab37b66690adeec73b1fb35402aa184d
atom_change=none
atom_requested=${ALLPLAY_ATOM_BSA:-keep}
atom_candidate=$atom_dir/service.kafel
atom_active=$atom_dir/active.kafel

atom_factory() {
    [ ! -L "$atom_policy" ] && [ -f "$atom_policy" ] &&
        [ "$(sha256sum "$atom_policy" | cut -d' ' -f1)" = "$atom_original" ]
}
atom_owned() {
    [ -f "$atom_candidate" ] && [ ! -L "$atom_candidate" ] &&
        [ "$atom_candidate" -ef "$atom_policy" ]
}
atom_restart() {
    old=$(stat -c '%d:%i:%Z' "$atom_socket" 2>/dev/null || :)
    sv -w 15 restart bsa_server || return 1
    attempt=0
    while [ "$attempt" -lt 20 ]; do
        sleep 1
        attempt=$((attempt+1))
        if [ -S "$atom_socket" ] && [ "$(stat -c '%d:%i:%Z' "$atom_socket")" != "$old" ] &&
           "$atom_rootd" --atom-health; then
            sleep 1
            "$atom_rootd" --atom-health && return 0
        fi
    done
    return 1
}
atom_restore() {
    if atom_owned; then
        rm -f "$atom_active" || return 1
        umount "$atom_policy" || return 1
        atom_factory && atom_restart || return 1
    else
        atom_factory || return 1
    fi
    rm -f "$atom_candidate" "$atom_active"
}
atom_exit() {
    rc=$?
    trap - EXIT HUP INT TERM
    if [ "$atom_change" = enabling ]; then
        echo "Rolling back AllPlay BSA configuration" >&2
        if ! atom_restore; then
            echo "BSA rollback incomplete. Reboot the head unit to restore the factory service." >&2
        fi
        rc=1
    elif [ "$atom_change" = prepared ]; then
        rm -f "$atom_candidate"
    fi
    echo "restart_media exit=$rc"
    exit "$rc"
}
atom_apply() {
    case "$atom_change" in
        none) return 0 ;;
        remove) atom_restore || fail "Factory BSA recovery failed"; return 0 ;;
    esac
    atom_factory || fail "BSA policy changed during upgrade"
    atom_change=enabling
    mount --bind "$atom_candidate" "$atom_policy"
    atom_owned && atom_restart || fail "BSA service did not recover"
    ln "$atom_candidate" "$atom_active"
    "$atom_rootd" --check-bluetooth || fail "BSA transport is not ready"
}
atom_commit() {
    if [ "$atom_change" = enabling ]; then
        "$atom_rootd" --check-bluetooth || fail "BSA unavailable after startup"
        atom_change=none
    fi
}
atom_prepare() {
    [ "$diagnostics" = 0 ] || fail "ATOM requires a complete package"
    grep -Eq '^vendor_id[[:space:]]*:[[:space:]]*GenuineIntel$' /proc/cpuinfo &&
        grep -Eq '^model name[[:space:]]*:.*Atom.*A3950([[:space:]]|$)' /proc/cpuinfo ||
        fail "Intel Atom A3950 required"
    allow_exec "$atom_rootd"
    "$atom_rootd" --atom-platform || fail "Incompatible MCU2 radio platform"
    [ "${ALLPLAY_BT_ADAPTER:-auto}" != rear ] || fail "ATOM has no rear BSA adapter"
    case "$atom_requested" in
        keep) return 0 ;;
        on|off) ;;
        *) fail "ALLPLAY_ATOM_BSA must be on or off" ;;
    esac
    # Reverting our own mount must also work if a dependency stopped loading.
    if [ "$atom_requested" = on ]; then
        "$atom_rootd" --atom-firmware || fail "Unsupported BSA firmware"
    fi
    [ ! -L "$atom_dir" ] || fail "Unexpected BSA directory"
    if [ ! -d "$atom_dir" ]; then mkdir -m 700 "$atom_dir"; fi
    [ "$(stat -c '%u:%a' "$atom_dir")" = 0:700 ] || fail "Unsafe BSA directory"
    if atom_owned; then
        if [ "$atom_requested" = off ]; then atom_change=remove; return 0; fi
        [ "$atom_policy" -ef "$atom_active" ] && "$atom_rootd" --check-bluetooth ||
            fail "Unconfirmed BSA configuration. Restore with ALLPLAY_ATOM_BSA=off"
        return 0
    fi
    atom_factory || fail "Unknown factory BSA policy"
    [ "$atom_requested" = on ] || return 0
    awk -v path="$atom_policy" '$5 == path { found=1 } END { exit found }' "$mountinfo" ||
        fail "Existing BSA policy mount"
    "$atom_rootd" --atom-health || fail "Factory BSA service is not ready"
    rm -f "$atom_candidate" "$atom_active"
    atom_change=prepared
    trap atom_exit EXIT
    trap 'exit 1' HUP INT TERM
    (umask 077
     sed 's/^\([[:space:]]*\)fcntl { cmd == F_GETFD || cmd == F_SETFL },$/\1fcntl { cmd == F_GETFD || cmd == F_SETFL || cmd == F_GETFL },\n\1dup,/' \
         "$atom_policy" > "$atom_candidate")
    grep -q 'cmd == F_GETFL' "$atom_candidate" && grep -q '^[[:space:]]*dup,$' "$atom_candidate" ||
        fail "Missing BSA permissions"
    /bin/minijail0 -n --kafel -S "$atom_candidate" -- /bin/true || fail "Invalid BSA service policy"
}
atom_prepare
