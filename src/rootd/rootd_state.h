#pragma once

#include "adapter_address.h"

#ifdef __cplusplus
extern "C" {
#endif

// A controller can be present while the corresponding switch is off.
// Unknown (e.g. a bus timeout) must not be presented as missing hardware.
enum { HCI_MISSING = -2, HCI_UNKNOWN = -1 };
#ifdef ALLPLAY_ATOM
enum { HCI_BSA = -3 };
#endif
typedef enum {
    WIFI_UNKNOWN, WIFI_MISSING, WIFI_STANDBY, WIFI_READY, WIFI_NO_LINK, WIFI_STARTING
} WifiDevice;
// Positive states mean sharing is requested. Only ACTIVE confirms routing.
typedef enum {
    SIM_SHARE_UNAVAILABLE = -1, SIM_SHARE_OFF = 0, SIM_SHARE_WAIT_AP,
    SIM_SHARE_WAIT_CELL, SIM_SHARE_ACTIVE, SIM_SHARE_ERROR
} SimShareState;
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
    SimShareState sim_share;
    bool mfi_missing; // True only after both the chip and file identity are unavailable.
} RootdState;

// v5 <bluetooth> <hotspot> <pending> <hci> <role> <wifi> <va_block> <sim_share> <mfi_missing>
// v1 carries the first three values, v2 the first six, v3 the first seven and v4 the first eight.
bool rootd_state_read(const char *path, RootdState *out);

#ifndef DEVICES_VIEW_ONLY
// Called on the rootd main thread under its single-instance lock.
void rootd_state_open(void);
bool rootd_state_previous(int *bluetooth, int *hotspot);
// Pending bit 0 means Bluetooth is changing, bit 1 means hotspot is changing.
// No passwords, network names or device addresses.
void rootd_state_publish(int bluetooth, int hotspot, unsigned pending_mask, RootdRadios radios,
                         int va_block, SimShareState sim_share, bool mfi_missing);
void rootd_state_close(void);
#endif

#ifdef __cplusplus
}
#endif
