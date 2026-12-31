#pragma once
#include "rootd_control.h"
#include <dbus/dbus.h>

typedef struct {
    char owner[DBUS_MAXIMUM_NAME_LENGTH + 1], address[18];
} AtomStack;

bool atom_stack(DBusConnection *bus, AtomStack *out);
bool atom_phone_bonded(DBusConnection *bus, const AtomStack *stack, const char *id);
bool atom_searching(void);
void atom_phones_close(DBusConnection *bus, const AtomStack *stack);
// Only an explicit choice in AllPlay enrolls a factory bond for CarPlay.
// Returns a freshly confirmed phone ID or NULL.
const char *atom_phones(DBusConnection *bus, const AtomStack *stack, gid_t group,
                        long long now, const PairCommand *pair, const DeviceCommand *device,
                        bool ready, const char *calling, bool active);
