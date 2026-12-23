#pragma once

#define HOTSPOT_INFO_PATH "/run/allplay-rootd.sim-info"

// One private SOCK_SEQPACKET reply to the settings view. Never persisted.
typedef struct {
    char ssid[33], password[65];
} HotspotInfo;
