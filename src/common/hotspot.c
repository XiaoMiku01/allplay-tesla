#include "hotspot.h"
#include "radio_snapshot.h"

#include <arpa/inet.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static bool host(const char *text, unsigned prefix, uint32_t *addr) {
    struct in_addr v;
    if (!text || prefix < 1 || prefix > 30 || inet_pton(AF_INET, text, &v) != 1) return false;
    *addr = ntohl(v.s_addr);
    uint32_t suffix = UINT32_MAX >> prefix;
    unsigned first = *addr >> 24;
    return first && first != 127 && first < 224 && (*addr >> 16) != 0xa9fe &&
           (*addr & suffix) && (*addr & suffix) != suffix;
}

bool hotspot_valid(const Hotspot *link) {
    static const char allowed[] = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_.-";
    uint32_t addr;
    return link && link->index && link->index <= INT_MAX &&
           link->ifname[0] && link->ifname[0] != '-' &&
           memchr(link->ifname, 0, sizeof link->ifname) &&
           strcmp(link->ifname, ".") && strcmp(link->ifname, "..") && strcmp(link->ifname, "lo") &&
           strspn(link->ifname, allowed) == strlen(link->ifname) &&
           memchr(link->ip, 0, sizeof link->ip) && host(link->ip, link->prefix, &addr);
}

bool hotspot_equal(const Hotspot *a, const Hotspot *b) {
    return a && b && a->index == b->index && a->prefix == b->prefix &&
           !strcmp(a->ip, b->ip) && !strcmp(a->ifname, b->ifname);
}

bool hotspot_contains(const Hotspot *link, const char *peer_ipv4) {
    uint32_t local, peer;
    return hotspot_valid(link) && host(link->ip, link->prefix, &local) &&
           host(peer_ipv4, link->prefix, &peer) && local != peer &&
           ((local ^ peer) >> (32 - link->prefix)) == 0;
}

bool hotspot_network(const Hotspot *link, char cidr[19]) {
    if (!hotspot_valid(link)) return false;
    struct in_addr v;
    char ip[16];
    if (inet_pton(AF_INET, link->ip, &v) != 1) return false;
    v.s_addr &= htonl(UINT32_MAX << (32 - link->prefix));
    if (!inet_ntop(AF_INET, &v, ip, sizeof ip)) return false;
    return snprintf(cidr, 19, "%s/%u", ip, link->prefix) < 19;
}

static int format(char line[64], const Hotspot *link) {
    return snprintf(line, 64, "v1 %u %s %s %u", link->index, link->ifname, link->ip, link->prefix);
}

bool hotspot_publish(const char *path, const Hotspot *link, gid_t group) {
    static int fd = -1;
    if (!hotspot_valid(link)) return radio_publish(&fd, path, NULL, 0, group) && !link;
    char line[64];
    int n = format(line, link);
    line[n] = '\n';
    return radio_publish(&fd, path, line, n + 1, group);
}

bool hotspot_read(const char *path, Hotspot *out) {
    if (!out) return false;
    *out = (Hotspot){0};
    char line[64], canonical[64];
    Hotspot link = {0};
    unsigned long index;
    // Production always uses the root-owned path. Local UI previews run as the caller.
    uid_t owner = path && strcmp(path, HOTSPOT_PATH) ? geteuid() : 0;
    if (!radio_read(path, line, sizeof line, owner) ||
        sscanf(line, "v1 %10lu %15s %15s %2u", &index, link.ifname, link.ip, &link.prefix) != 4 ||
        index > INT_MAX) return false;
    link.index = (unsigned)index;
    if (!hotspot_valid(&link) || format(canonical, &link) < 0 || strcmp(line, canonical)) return false;
    *out = link;
    return true;
}
