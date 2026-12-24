#pragma once

#include "rootd_front_patch.h"

typedef enum { FRONT_WAIT, FRONT_REPAIR, FRONT_FALLBACK } FrontAction;

// Owned by the main thread. The repair budget belongs to the physical
// front seat and survives BlueZ re-registration and HCI index changes.
typedef struct {
    AllplayAdapter observed;
    FrontPatch patch;
    FrontFirmware last;
    long long last_sample, next_probe, warm_since, retry_after;
    unsigned attempts;
    bool fallback;
} FrontGuard;

bool rootd_front_parked(void);
bool rootd_front_stationary(const char *gear, const char *speed);
bool rootd_front_probe_due(const FrontGuard *guard, const AllplayAdapter *a, long long now);
bool rootd_front_same_patch(const FrontPatch *a, const FrontPatch *b);
FrontAction rootd_front_sample(FrontGuard *guard, const AllplayAdapter *a, long long now,
                               FrontFirmware fw, const FrontPatch *patch);
AdapterRole rootd_front_target(const FrontGuard *guard, AdapterRole requested);
// Commit only after rechecking the front hardware and all idle conditions.
bool rootd_front_begin(FrontGuard *guard, FrontAction action, long long now);
void rootd_front_forget(FrontGuard *guard);
