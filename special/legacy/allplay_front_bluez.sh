#!/bin/bash
# Runtime-only switches for AllPlay wireless CarPlay on a TCU car (lost on reboot).
#
#   fw-open    standalone TCU lab only, when allplay-rootd is absent
#   fw-close   remove those rules again
#   bluez-on   drive the front TCU radio with BlueZ (firmware's own bluez-tcu path)
#   bluez-off  return to the stock Synergy stack (qca-tcu)
#   status     print what is active
#
# The front radio's Synergy stack has no API for SDP/RFCOMM, so iAP2 needs
# BlueZ. The firmware already ships btattach -P h4 /dev/ttyBtTcu, the
# btattach.tcu sandbox and "btd stack-bluez"; only bt-type never selects it.
# Pairings are per stack: phones must be paired again after each switch.
set -u
APP_USER=${ALLPLAY_USER:-tesla}
OVERRIDE=/run/allplay/bt-type

# This older TCU-only utility also runs without the native receiver package.
# Keep it separate from the daemon. Never infer an AP from the default route.
STATE=/run/allplay-front-fw.rules
rule() { iptables --wait 1 "$@"; }

chain_for() {
    local base=$1 flag=$2 parent chain rules
    parent=$(rule -S "$base") || return 1
    chain=$(awk -v base="$base" -v flag="$flag" -v dev="$dev" '
        NF==6 && $1=="-A" && $2==base && $3==flag && $4==dev && $5=="-j" {print $6}
    ' <<<"$parent")
    [[ $chain =~ ^[a-zA-Z0-9_.][a-zA-Z0-9_.-]*$ ]] || return 1
    rules=$(rule -S "$chain") || return 1
    awk -v chain="$chain" '
        NR==1 && $0=="-N "chain {declared=1; next}
        $1!="-A" || $2!=chain || deny {exit 1}
        $3=="-j" && (($4=="DROP" && NF==4) ||
            ($4=="REJECT" && (NF==4 || (NF==6 && $5=="--reject-with")))) {deny=NR-1}
        END {if (!declared || !deny || deny!=NR-1) exit 1; print chain,deny}
    ' <<<"$rules"
}

detect_tcu() {
    local links addr in out
    # The reference TCU uses VLAN 22 for the hotspot and VLAN 21 for station traffic.
    links=$(ip -d -o link show type vlan) || return 1
    dev=$(awk '$2 ~ /@eth0:$/ && /vlan .*id 22([[:space:]]|$)/ && /<([^>]*,)?UP[,>]/ {
        sub(/@eth0:$/, "", $2); print $2
    }' <<<"$links")
    [[ $dev =~ ^[a-zA-Z0-9_][a-zA-Z0-9_.-]*$ ]] || return 1
    addr=$(ip -o -4 addr show dev "$dev" scope global) || return 1
    cidr=$(awk '$3=="inet" {print $4}' <<<"$addr")
    [[ $cidr =~ ^([0-9]{1,3}\.){3}[0-9]{1,3}/([1-9]|[12][0-9]|30)$ ]] || return 1
    local_ip=${cidr%/*}
    in=$(chain_for INPUT -i) && out=$(chain_for OUTPUT -o) || return 1
    read -r input in_pos <<<"$in"
    read -r output out_pos <<<"$out"
    [[ $input != "$output" ]]
}

# This kernel has no xt_comment. Record only successful insertions. The exact
# specifications remain usable even after an address change or interface loss.
add_rule() {
    local chain=$1 pos=$2
    shift 2
    rule -C "$chain" "$@" 2>/dev/null && return 0
    [[ $? == 1 ]] || return 1
    rule -I "$chain" "$pos" "$@" || return 1
    printf '%s\n' "$chain $*" >>"$STATE" || { rule -D "$chain" "$@"; return 1; }
}

fw_close() {
    local spec failed=0
    [[ -f "$STATE" ]] || return 0
    while read -r -a spec; do
        rule -D "${spec[@]}" 2>/dev/null && continue
        rule -C "${spec[@]}" 2>/dev/null
        [[ $? == 1 ]] || failed=1
    done <"$STATE"
    [[ $failed == 0 ]] && rm -f "$STATE"
}

fw_open() {
    if [[ -S /run/allplay-rootd.sock ]]; then
        echo 'allplay-rootd manages the hotspot. Use the AllPlay switches.' >&2
        return 1
    fi
    local uid
    uid=$(id -u "$APP_USER") && [[ $uid =~ ^[1-9][0-9]*$ ]] || return 1
    fw_close || return 1
    detect_tcu || { echo 'No unique active TCU hotspot and dedicated firewall chains' >&2; return 1; }
    local src=("$input" "$in_pos" -i "$dev" -s "$cidr" -d "$local_ip")
    add_rule "${src[@]}" -m conntrack --ctstate ESTABLISHED,RELATED -j ACCEPT &&
    add_rule "${src[@]}" -p tcp --dport 7000 -m conntrack --ctstate NEW -j ACCEPT &&
    add_rule "${src[@]}" -p udp -j ACCEPT &&
    add_rule "$output" "$out_pos" -o "$dev" -s "$local_ip" -d "$cidr" -m owner --uid-owner "$uid" -j ACCEPT ||
        { fw_close; return 1; }
}

case "${1:-status}" in
fw-open|fw-close)
    umask 077
    exec 9>/run/allplay-front-fw.lock || exit 1
    flock -n 9 || exit 1
    if [[ $1 == fw-open ]]; then fw_open; else fw_close; fi ;;
bluez-on)
    mkdir -p /run/allplay
    printf '#!/bin/sh\necho bluez-tcu\n' > "$OVERRIDE"; chmod 755 "$OVERRIDE"
    mountpoint -q /usr/bin/bt-type 2>/dev/null || grep -q " /usr/bin/bt-type " /proc/mounts ||
        mount --bind "$OVERRIDE" /usr/bin/bt-type || exit 1
    sv restart btd; sleep 5; sv restart qtcar-bluetooth ;;
bluez-off)
    grep -q " /usr/bin/bt-type " /proc/mounts && umount /usr/bin/bt-type
    sv force-stop btattach; sv restart btd; sleep 5; sv restart qtcar-bluetooth ;;
status)
    echo "bt-type=$(/usr/bin/bt-type)"
    sv status btd btattach bluetoothd qtcar-bluetooth 2>&1
    echo "bt-front=$(cat /var/run/btd/bt-front 2>/dev/null) bt-rear=$(cat /var/run/btd-rear/bt-rear 2>/dev/null)"
    if detect_tcu; then rule -S "$input"; rule -S "$output"; else echo "TCU hotspot policy unavailable"; fi ;;
*) echo "usage: $0 fw-open|fw-close|bluez-on|bluez-off|status" >&2; exit 2 ;;
esac
