#pragma once
#include "rootd_control.h"
#include <dbus/dbus.h>

#ifdef __cplusplus
extern "C" {
#endif

// Main thread only. The profile dispatcher remains free to handle Agent1.
// An absent adapter ends this UI session, including any discovery we own.
void rootd_discovery_tick(DBusConnection *bus, const AllplayAdapter *adapter,
                          const PairCommand *command, const char *path, gid_t group, long long now_ms);
bool rootd_discovery_active(void);

#ifdef __cplusplus
}
#endif
