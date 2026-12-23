#pragma once
#include "hotspot.h"

// Main thread only. NULL withdraws only the rules we installed.
bool rootd_firewall_sync(const Hotspot *link, uid_t uid, long long now_ms);
