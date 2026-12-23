#pragma once
#include "adapter_address.h"

#ifdef __cplusplus
extern "C" {
#endif

// Main-thread lifecycle. Pairing may start before iAP2 is configured.
// stop() clears the in-memory configuration. Starting twice is safe.
bool rootd_bluetooth_start(const AllplayAdapter *adapter);
bool rootd_bluetooth_running(void);
void rootd_bluetooth_stop(void);

#ifdef __cplusplus
}
#endif
