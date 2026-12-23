#pragma once

#include "hotspot.h"
#include "rootd_state.h"

// Main thread, under rootd's single-instance lock. Call with requested=false
// on startup and shutdown. A missing AP suspends an existing request.
SimShareState rootd_sim_share_sync(bool requested, const Hotspot *ap, long long now_ms);
