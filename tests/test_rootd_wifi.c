// Every interface, radio and address is synthetic. No system network queries.
#define _GNU_SOURCE
#include "rootd_wifi.h"
#include <arpa/inet.h>
#include <assert.h>
#include <errno.h>
#include <ifaddrs.h>
#include <linux/if_vlan.h>
#include <linux/sockios.h>
#include <net/if.h>
#include <netpacket/packet.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>

static int marker_error, parent_error, list_error, vlan_error;
static bool module, bridged;
static unsigned ap_index = 8, queries;
static struct ifaddrs entries[12];
static struct sockaddr_ll links[12];
static struct sockaddr_in ips[12], masks[12];
static size_t count;

static struct ifaddrs *add(char *name) {
    assert(count < 12);
    struct ifaddrs *p = &entries[count];
    if (count) entries[count-1].ifa_next = p;
    ++count;
    *p = (struct ifaddrs){.ifa_flags = IFF_UP, .ifa_name = name};
    return p;
}

static void link_entry(char *name, int index) {
    struct sockaddr_ll *ll = &links[count];
    *ll = (struct sockaddr_ll){.sll_family = AF_PACKET, .sll_ifindex = index};
    add(name)->ifa_addr = (struct sockaddr *)ll;
}

static void address(char *name, const char *ip, const char *mask) {
    struct sockaddr_in *a = &ips[count], *m = &masks[count];
    struct ifaddrs *p = add(name);
    a->sin_family = m->sin_family = AF_INET;
    assert(inet_pton(AF_INET, ip, &a->sin_addr) == 1);
    assert(inet_pton(AF_INET, mask, &m->sin_addr) == 1);
    p->ifa_addr = (struct sockaddr *)a;
    p->ifa_netmask = (struct sockaddr *)m;
}

int __wrap_getifaddrs(struct ifaddrs **list) {
    ++queries;
    if (list_error) { errno = list_error; return -1; }
    *list = count ? entries : NULL;
    return 0;
}

void __wrap_freeifaddrs(struct ifaddrs *list) { assert(!list || list == entries); }

int __wrap_stat(const char *path, struct stat *st) {
    errno = ENOENT;
    if (!strcmp(path, "/sys/bus/platform/devices/TCU0001:00")) errno = marker_error;
    else if (!strcmp(path, "/sys/bus/platform/devices")) errno = parent_error;
    else if (!strcmp(path, "/var/lib/wifi-bt-module-name") && module) errno = 0;
    else if (!strcmp(path, "/sys/class/net/radio/phy80211") ||
             !strcmp(path, "/sys/class/net/station/phy80211")) errno = 0;
    else if (bridged && (!strcmp(path, "/sys/class/net/radio/master") ||
                        !strcmp(path, "/sys/class/net/tether/brif/radio"))) errno = 0;
    if (errno) return -1;
    st->st_mode = S_IFDIR | 0755;
    return 0;
}

int __wrap_ioctl(int fd, unsigned long op, ...) {
    assert(fd >= 0 && op == SIOCGIFVLAN);
    va_list args;
    va_start(args, op);
    struct vlan_ioctl_args *v = va_arg(args, struct vlan_ioctl_args *);
    va_end(args);
    if (vlan_error) { errno = vlan_error; return -1; }
    if (!strcmp(v->device1, "eth0")) { errno = EINVAL; return -1; }
    if (v->cmd == GET_VLAN_VID_CMD) v->u.VID = !strcmp(v->device1, "wlan1") ? 21 : 22;
    else {
        assert(v->cmd == GET_VLAN_REALDEV_NAME_CMD);
        strcpy(v->u.device2, !strcmp(v->device1, "other") ? "eth1" : "eth0");
    }
    return 0;
}

int local_ap(unsigned index) {
    assert(index == 7 || index == 8);
    if (!ap_index) return -1;
    return index == ap_index || ap_index == 99;
}

static Hotspot probe(int on, long long now, WifiDevice expected) {
    Hotspot out;
    memset(&out, 0xcc, sizeof out);
    assert(rootd_wifi_probe(on, now, &out) == expected);
    if (expected == WIFI_READY) assert(hotspot_valid(&out));
    else assert(!out.index && !out.ip[0] && !out.ifname[0] && !out.prefix);
    return out;
}

int main(void) {
    probe(0, 0, WIFI_STANDBY);
    probe(-1, 10, WIFI_UNKNOWN);
    assert(!queries);
    link_entry("eth0", 2);
    link_entry("wlan1", 3); // A misleading name on the station VLAN.
    address("wlan1", "192.168.22.2", "255.255.255.0");
    link_entry("other", 4);
    address("other", "10.1.2.3", "255.255.255.0");
    probe(1, 1000, WIFI_STARTING);
    link_entry("ap-renamed", 16);
    entries[5].ifa_flags = 0;
    address("ap-renamed", "10.11.9.1", "255.255.254.0");
    probe(1, 15000, WIFI_STARTING);
    probe(1, 16000, WIFI_NO_LINK);
    entries[5].ifa_flags = IFF_UP;
    Hotspot out = probe(1, 17000, WIFI_READY);
    assert(out.index == 16 && !strcmp(out.ifname, "ap-renamed") &&
           !strcmp(out.ip, "10.11.9.1") && out.prefix == 23);
    vlan_error = EACCES;
    probe(1, 18000, WIFI_UNKNOWN);
    vlan_error = 0;
    masks[6].sin_addr.s_addr = inet_addr("255.0.255.0");
    probe(1, 19000, WIFI_STARTING);
    masks[6].sin_addr.s_addr = inet_addr("255.255.255.0");
    address("ap-renamed", "10.11.9.2", "255.255.255.0");
    probe(1, 20000, WIFI_UNKNOWN);
    list_error = ENOMEM;
    probe(1, 21000, WIFI_UNKNOWN);
    list_error = 0;

    marker_error = EACCES;
    probe(0, 22000, WIFI_UNKNOWN);
    marker_error = parent_error = ENOENT;
    probe(0, 23000, WIFI_UNKNOWN);
    parent_error = 0;
    count = 0;
    probe(0, 24000, WIFI_MISSING);
    probe(1, 25000, WIFI_STARTING);
    probe(1, 40000, WIFI_MISSING);
    module = true;
    probe(0, 41000, WIFI_STANDBY);
    module = false;
    link_entry("station", 7);
    address("station", "10.0.0.8", "255.255.255.0");
    probe(0, 42000, WIFI_STANDBY);
    probe(1, 43000, WIFI_STARTING);
    probe(1, 58000, WIFI_NO_LINK);
    link_entry("radio", 8);
    address("radio", "172.17.5.65", "255.255.255.192");
    out = probe(1, 59000, WIFI_READY);
    assert(out.index == 8 && out.prefix == 26 && !strcmp(out.ip, "172.17.5.65"));
    ap_index = 99; // Two APs cannot be distinguished by their addresses alone.
    probe(1, 60000, WIFI_UNKNOWN);
    ap_index = 0;
    probe(1, 61000, WIFI_UNKNOWN);
    ap_index = 8;
    bridged = true;
    link_entry("unrelated", 9);
    address("unrelated", "192.168.1.1", "255.255.255.0");
    probe(1, 62000, WIFI_STARTING);
    link_entry("tether", 11);
    address("tether", "192.168.3.1", "255.255.255.240");
    out = probe(1, 63000, WIFI_READY);
    assert(out.index == 11 && !strcmp(out.ifname, "tether") &&
           !strcmp(out.ip, "192.168.3.1") && out.prefix == 28);
    probe(0, 64000, WIFI_STANDBY);
    puts("PASS TCU VLAN, local AP, bridge, station exclusion, masks, ambiguity and recovery");
}
