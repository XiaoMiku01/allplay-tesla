#pragma once

#include "adapter_address.h"

#ifdef __cplusplus
extern "C" {
#endif

// A controller can be present while the corresponding switch is off.
// Unknown (e.g. a bus timeout) must not be presented as missing hardware.
enum { HCI_MISSING = -2, HCI_UNKNOWN = -1 };
typedef enum {
    WIFI_UNKNOWN, WIFI_MISSING, WIFI_STANDBY, WIFI_READY, WIFI_NO_LINK, WIFI_STARTING
} WifiDevice;
typedef struct {
    int hci; // HCI index or one of the negative values above
    AdapterRole role;
    WifiDevice wifi;
} RootdRadios;
typedef struct {
    int bluetooth, hotspot;
    unsigned pending;
    RootdRadios radios;
    int va_block; // -1 unavailable, 0 off, 1 on
} RootdState;

// v3 <bluetooth> <hotspot> <pending> <hci> <role> <wifi> <va_block>
// v1 carries the first three values and v2 the first six.
bool rootd_state_read(const char *path, RootdState *out);

#ifndef DEVICES_VIEW_ONLY
// Called on the rootd main thread under its single-instance lock.
void rootd_state_open(void);
bool rootd_state_previous(int *bluetooth, int *hotspot);
// Pending bit 0 means Bluetooth is changing, bit 1 means hotspot is changing.
// No passwords, network names or device addresses.
void rootd_state_publish(int bluetooth, int hotspot, unsigned pending_mask, RootdRadios radios,
                         int va_block);
void rootd_state_close(void);
#endif

#ifdef __cplusplus
}
#endif
