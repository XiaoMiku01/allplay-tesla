#pragma once
#include "hotspot_info.h"
#include <stdbool.h>

bool atom_wifi_credentials(HotspotInfo *info);
bool atom_wifi_beacon_lost(void);
bool atom_wifi_chanspec(unsigned *out);
