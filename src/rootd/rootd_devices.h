#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <sys/types.h>

#define DEVICE_PATH_SIZE sizeof("/org/bluez/hci65534/dev_00_00_00_00_00_00")
#define DEVICES_PATH "/run/allplay-rootd.devices"
#define PAIRING_PATH "/run/allplay-rootd.pairing"
#define DEVICE_LIMIT 64
#define DEVICE_ID_SIZE 18  // AA_BB_CC_DD_EE_FF

enum {
    DEVICE_CONNECTED = 1, DEVICE_BLOCKED = 2, DEVICE_IAP = 4,
    DEVICE_CONNECTING = 8, DEVICE_ACTIVE = 16, DEVICE_REMOVING = 32,
    DEVICE_CONNECT_FAILED = 64, DEVICE_REMOVE_FAILED = 128
};
typedef struct {
    char id[DEVICE_ID_SIZE];
    unsigned flags;
    char name[256];
} PairedDevice;

typedef struct {
    char adapter[18]; // Local controller address, bound to every row.
    size_t count;
    bool ready; // can initiate a CarPlay connection now
    PairedDevice items[DEVICE_LIMIT];
} PairedDevices;

#ifndef DEVICES_VIEW_ONLY
#include "adapter_address.h"
#endif

#ifdef __cplusplus
extern "C" {
#endif
// v2 <adapter> <ready> <count>\n followed by <id> <flags> <name>\n in ID order.
bool device_id_valid(const char *id);
bool device_copy_name(char *dest, size_t capacity, const char *source);
bool device_adapter_valid(const char *address);
bool devices_read(const char *path, PairedDevices *out);
#ifndef DEVICES_VIEW_ONLY
struct DBusMessage;
bool device_on_adapter(const AllplayAdapter *adapter, const char *path);
bool devices_parse(struct DBusMessage *reply, PairedDevices *out, const AllplayAdapter *adapter);
bool devices_publish(const char *path, const PairedDevices *list, gid_t group);
#endif

#ifdef __cplusplus
}
#endif
