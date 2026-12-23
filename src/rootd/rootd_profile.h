#pragma once

#include "adapter_address.h"
#include <stdbool.h>

#define CARPLAY_UUID "ec884348-cd41-40a2-9727-575d50bf1fd3"
#define WIRELESS_IAP_UUID "00000000-deca-fade-deca-deafdecacaff"

#ifdef __cplusplus
extern "C" {
#endif

// One private bus connection per Bluetooth enable cycle. These functions
// are serialized. A false pump result requires stop before re-registration.
bool rootd_profile_start(const AllplayAdapter *adapter);
bool rootd_profile_pump(int timeout_ms);
void rootd_profile_stop(void);

#ifdef __cplusplus
}
#endif
