#pragma once
#include "phones.h"
#include "bsa.h"
#include "wifi.h"

bool atom_cpu(const char *info);
bool atom_platform(void);
bool atom_transport(void);
bool atom_online(DBusConnection *bus, gid_t group, char address[18]);
void atom_off(DBusConnection *bus);
bool atom_reap(void);
void atom_cancel(void);
void atom_tick(DBusConnection *bus, gid_t group, long long now, bool ready,
               const PairCommand *pair, const DeviceCommand *device);
