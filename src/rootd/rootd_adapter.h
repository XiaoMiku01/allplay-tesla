#pragma once
#include "adapter_address.h"
#include <dbus/dbus.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    char front[9], rear[9];
    char front_address[18], rear_address[18];
} AdapterHints;

typedef enum { RADIO_UNKNOWN = -1, RADIO_UNUSABLE, RADIO_CLASSIC, RADIO_VIRTUAL } RadioKind;
typedef RadioKind (*AdapterProbe)(const AllplayAdapter *adapter);

// ADAPTER_UNKNOWN selects automatically. A required seat must also match
// the native stack address. Return 1 for a selection, 0 for no eligible
// BR/EDR controller and -1 if the inventory or a probe could not be verified.
int rootd_adapter_choose(DBusMessage *objects, const AdapterHints *hints,
                         AdapterProbe probe, AdapterRole required, const char *avoid_address,
                         AllplayAdapter *out);
int rootd_adapter_find(DBusConnection *bus, AdapterRole required, const char *avoid_address,
                       AllplayAdapter *out);
// 1 = same controller, 0 = absent/replaced, -1 = temporarily unavailable.
int rootd_adapter_live(DBusConnection *bus, const AllplayAdapter *adapter);
// Only the two verified front TCU hardware signatures are recognized.
typedef enum { FRONT_FW_UNKNOWN, FRONT_FW_COLD, FRONT_FW_WARM } FrontFirmware;
FrontFirmware rootd_adapter_front_firmware(DBusConnection *bus, const AllplayAdapter *adapter);
// Uncertain identity, missing properties and incomplete inventories are never idle.
bool rootd_adapter_front_idle(DBusConnection *bus, const AllplayAdapter *adapter);
typedef enum { ADAPTER_UUID_FAILED, ADAPTER_UUID_OK, ADAPTER_UUID_BUSY } AdapterUuidResult;
// Replace the advertised UUID or ensure it is absent. BUSY leaves the
// controller usable and the caller can retry without re-registering profiles.
AdapterUuidResult rootd_adapter_set_uuid(const AllplayAdapter *adapter, const char *uuid, bool enabled);
bool rootd_adapter_services(DBusConnection *bus, const AllplayAdapter *adapter);

#ifdef __cplusplus
}
#endif
