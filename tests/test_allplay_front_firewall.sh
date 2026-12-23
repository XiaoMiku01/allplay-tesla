#!/bin/bash
# All commands run against fixtures, including when the test runs as root.
set -eu
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
src=$(dirname "$0")/../special/legacy/allplay_front_bluez.sh
# Redirect the legacy script's private /run files and replace the external
# commands in the test copy. The mock has no access to any real firewall.
sed -e 's|/run/allplay-|./allplay-|g' -e 's|iptables --wait 1|./filter|' \
    -e 's|$(ip |$(./links |g' -e 's|$(id -u |$(./uid |' "$src" >"$tmp/helper"
cd "$tmp"
cat >uid <<'STUB'
#!/bin/sh
echo 1207
STUB
cat >links <<'STUB'
#!/bin/sh
case "$*" in
    '-d -o link show type vlan')
        echo '5: station@eth0: <BROADCAST,UP> vlan protocol 802.1Q id 21 <REORDER_HDR>'
        echo '9: road7@eth0: <BROADCAST,UP,LOWER_UP> vlan protocol 802.1Q id 22 <REORDER_HDR>'
        if test -e duplicate; then echo '10: other@eth0: <UP> vlan id 22 <REORDER_HDR>'; fi ;;
    '-o -4 addr show dev road7 scope global') echo '9: road7 inet 10.25.8.15/23 scope global' ;;
    *) exit 2 ;;
esac
STUB
cat >filter <<'STUB'
#!/bin/sh
case "$1 $2" in
    '-S INPUT') echo '-A INPUT -i road7 -j TEST_RX' ;;
    '-S OUTPUT') echo '-A OUTPUT -o road7 -j TEST_TX' ;;
    '-S TEST_RX')
        echo '-N TEST_RX'
        echo '-A TEST_RX -p icmp -j ACCEPT'
        echo '-A TEST_RX -j DROP'
        if test -e trailing; then echo '-A TEST_RX -j RETURN'; fi ;;
    '-S TEST_TX')
        echo '-N TEST_TX'
        echo '-A TEST_TX -j REJECT --reject-with icmp-port-unreachable' ;;
    '-C TEST_RX'|'-C TEST_TX')
        case "$*" in *ESTABLISHED,RELATED*) exit 0 ;; *) exit 1 ;; esac ;;
    '-I TEST_TX') test ! -f fail || exit 2; echo "$*" >>log ;;
    '-I TEST_RX'|'-D TEST_RX'|'-D TEST_TX') echo "$*" >>log ;;
    *) exit 2 ;;
esac
STUB
chmod +x filter links uid
for scenario in duplicate trailing; do
    touch "$scenario"
    if bash helper fw-open; then exit 1; fi
    [[ ! -e log ]]
    rm "$scenario"
done
bash helper fw-open
grep -q '^-I TEST_RX 2 -i road7 -s 10.25.8.15/23 -d 10.25.8.15 -p tcp ' log
grep -q '^-I TEST_TX 1 -o road7 -s 10.25.8.15 -d 10.25.8.15/23 -m owner --uid-owner 1207 ' log
[[ $(wc -l <log) == 3 ]]
touch duplicate
bash helper fw-close
[[ $(wc -l <log) == 6 && ! -e allplay-front-fw.rules ]]
rm duplicate log
touch fail
if bash helper fw-open; then exit 1; fi
[[ $(wc -l <log) == 4 && ! -e allplay-front-fw.rules ]]
if grep -q ESTABLISHED log; then exit 1; fi
echo 'PASS standalone TCU firewall selection, cleanup, existing policy and rollback'
