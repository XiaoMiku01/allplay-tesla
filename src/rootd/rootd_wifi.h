#pragma once

#include "hotspot.h"
#include "rootd_state.h"

#define EXTERNAL_WIFI_CONF_DEFAULT "/tmp/allplay-tesla/external-wifi.conf"

typedef struct {
    char ssid[33];
    char password[65];
    char ifname[16];
} ExternalWifiConfig;

// 1 = TCU (takes precedence), 0 = onboard path, -1 = platform unavailable.
int rootd_wifi_tcu(void);

// Passive checks only. The output is empty unless the live AP is unambiguous.
WifiDevice rootd_wifi_probe(int enabled, long long now_ms, Hotspot *out);

// External router Wi-Fi support (configured via external-wifi.conf).
bool rootd_external_wifi_load(ExternalWifiConfig *out);
WifiDevice rootd_external_wifi_probe(const ExternalWifiConfig *cfg, Hotspot *out);
