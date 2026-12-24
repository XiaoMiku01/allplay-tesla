#!/bin/bash
# Inspect the front adapter without starting a service, scanning or opening HCI.
set -eu

unknown() { printf 'front=unknown reason=%s\n' "$1" >&2; exit 2; }

# Bind reads to existing D-Bus owners. A disappearing service must not be
# activated by this diagnostic or silently replaced halfway through the check.
owner() {
    local reply
    reply=$(gdbus call --system --timeout 2 --dest org.freedesktop.DBus \
        --object-path /org/freedesktop/DBus --method org.freedesktop.DBus.GetNameOwner \
        "$1" 2>/dev/null) || return 1
    [[ $reply =~ (:([0-9]+\.)+[0-9]+) ]] || return 1
    printf '%s' "${BASH_REMATCH[1]}"
}

prop() {
    gdbus call --system --timeout 2 --dest "$1" --object-path "$2" \
        --method org.freedesktop.DBus.Properties.Get "$3" "$4" 2>/dev/null
}

address() {
    local value pattern="^\(<'(([[:xdigit:]]{2}:){5}[[:xdigit:]]{2})'>,\)$"
    value=$(prop "$@") || return 1
    [[ $value =~ $pattern ]] || return 1
    printf '%s' "${BASH_REMATCH[1]}" | tr 'a-f' 'A-F'
}

[[ -r /var/run/btd/bt-front ]] || unknown no-front-hci
hci=$(cat /var/run/btd/bt-front)
[[ $hci =~ ^hci[0-9]+$ && -d /sys/class/bluetooth/$hci ]] || unknown invalid-front-hci
stack=com.tesla.BluetoothStack
native=$(owner "$stack") || unknown front-stack-offline
bluez=$(owner org.bluez) || unknown bluez-offline
front=("$native" /BluetoothStack "$stack")
adapter=("$bluez" "/org/bluez/$hci" org.bluez.Adapter1)
addr=$(address "${front[@]}" adapterAddress) || unknown missing-front-address
bt=$(address "${adapter[@]}" Address) || unknown missing-bluez-address
[[ $addr == "$bt" && $addr != 00:00:00:00:00:00 ]] || unknown adapter-mismatch
[[ $(prop "${adapter[@]}" Powered) == '(<true>,)' ]] || unknown unpowered
[[ $(prop "${front[@]}" adapterAbnormal) == '(<false>,)' ]] || unknown abnormal
version=$(prop "${front[@]}" adapterHardwareVersion) || unknown missing-version
[[ $(owner "$stack") == "$native" && $(owner org.bluez) == "$bluez" &&
   $(cat /var/run/btd/bt-front) == "$hci" ]] || unknown stack-changing

selected=unknown
if [[ -s /run/allplay-rootd.adapter && -r /run/allplay-rootd.adapter ]]; then
    saved=$(tr 'a-f' 'A-F' < /run/allplay-rootd.adapter)
    if [[ $saved == "$addr" ]]; then selected=yes; else selected=no; fi
fi
printf 'controller=%s role=front allplay_selected=%s\n' "$hci" "$selected"

# Only these two LMP subversions have been correlated with direct QCA reads
# on this vehicle. Neither represents an over-the-air discovery test.
[[ -L /dev/ttyBtTcu && -c /dev/ttyBtTcu &&
   $(cat /etc/customer-version 2>/dev/null) == 2026.26.200.11 &&
   $(cat /sys/class/dmi/id/product_name 2>/dev/null) == Poppyseed &&
   $(prop "${front[@]}" adapterSoftwareVersion) == "(<'5.77'>,)" ]] || unknown unverified-platform
case "$version" in
    "(<'19776'>,)") echo 'front=warm-signature lmp_subversion=0x4D40' ;;
    "(<'4025'>,)")  echo 'front=cold-signature lmp_subversion=0x0FB9'; exit 1 ;;
    *) unknown unverified-version ;;
esac
