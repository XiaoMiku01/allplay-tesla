#pragma once
#include "adapter_address.h"
#include <dbus/dbus.h>

#ifdef __cplusplus
extern "C" {
#endif

// Serialized by the profile dispatcher. Borrows the private connection.
void rootd_pairing_start(DBusConnection *bus, const char *bluez_owner, const AllplayAdapter *adapter);
void rootd_pairing_event(DBusMessage *message);
void rootd_pairing_resume(void); // main thread only requests a refresh
void rootd_pairing_tick(void);   // dispatcher owns all D-Bus operations
void rootd_pairing_invalidate(void); // adapter or owner disappeared, skip native cleanup
void rootd_pairing_stop(void);

#ifdef __cplusplus
}
#endif
