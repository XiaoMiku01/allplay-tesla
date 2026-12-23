#pragma once

#include <stdbool.h>

// Main thread only, under rootd's single-instance lock. This reports our
// hosts mount, not reachability or the state of any download.
int rootd_domain_status(void); // 1 mounted, 0 absent, -1 unavailable
bool rootd_domain_set(bool enabled);
