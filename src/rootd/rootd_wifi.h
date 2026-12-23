#pragma once

#include "hotspot.h"
#include "rootd_state.h"

// Passive checks only. The output is empty unless the live AP is unambiguous.
WifiDevice rootd_wifi_probe(int enabled, long long now_ms, Hotspot *out);
