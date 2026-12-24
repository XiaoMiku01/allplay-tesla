#pragma once

#include "rootd_adapter.h"

// Owned by the main thread. The repair budget belongs to the physical
// front seat and survives BlueZ re-registration and HCI index changes.
typedef struct {
    AllplayAdapter observed;
    FrontFirmware last;
    long long last_sample, next_probe, warm_since, retry_after;
    unsigned attempts;
    bool cold;
} FrontGuard;

bool rootd_front_target(void);
bool rootd_front_tcu_ready(void);
bool rootd_front_parked(void);
bool rootd_front_stationary(const char *gear, const char *speed);
bool rootd_front_probe_due(const FrontGuard *guard, const AllplayAdapter *a, long long now);
bool rootd_front_sample(FrontGuard *guard, const AllplayAdapter *a, long long now,
                        FrontFirmware fw);
void rootd_front_attempt(FrontGuard *guard, long long now);
void rootd_front_forget(FrontGuard *guard);
