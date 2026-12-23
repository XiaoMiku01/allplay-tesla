#pragma once

#include <stdbool.h>
#include <sys/types.h>

#ifdef __cplusplus
extern "C" {
#endif

#define HOTSPOT_PATH "/run/allplay-rootd.hotspot"

typedef struct {
    char ifname[16], ip[16];
    unsigned prefix, index;
} Hotspot;

bool hotspot_valid(const Hotspot *link);
bool hotspot_equal(const Hotspot *a, const Hotspot *b);
bool hotspot_contains(const Hotspot *link, const char *peer_ipv4);
bool hotspot_network(const Hotspot *link, char cidr[19]);
bool hotspot_publish(const char *path, const Hotspot *link, gid_t group);
bool hotspot_read(const char *path, Hotspot *out);

#ifdef __cplusplus
}
#endif
