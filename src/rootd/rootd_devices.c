// Rootd writes one complete inventory at a time. The viewer only consumes the
// snapshot and addresses operations by BlueZ object id, never by name or row.
#define _GNU_SOURCE
#include "rootd_devices.h"

#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static bool canonical_id(const char *id, char separator) {
    if (!id || strnlen(id, DEVICE_ID_SIZE) != DEVICE_ID_SIZE - 1) return false;
    for (size_t i = 0; i < DEVICE_ID_SIZE - 1; ++i)
        if (i % 3 == 2 ? id[i] != separator : !strchr("0123456789ABCDEF", id[i])) return false;
    return true;
}

bool device_id_valid(const char *id) {
    return canonical_id(id, '_');
}

bool device_adapter_valid(const char *address) {
    return canonical_id(address, ':') && strcmp(address, "00:00:00:00:00:00") &&
           strcmp(address, "FF:FF:FF:FF:FF:FF");
}

// Bluetooth names are untrusted UTF-8. Never pass invalid input to Cairo or
// allow line breaks, terminal controls or directional overrides into a row.
bool device_copy_name(char *dest, size_t capacity, const char *source) {
    if (!source) return false;
    size_t used = 0;
    const unsigned char *s = (const unsigned char *)source;
    while (*s) {
        unsigned n, code;
        if (*s < 0x80) { n = 1; code = *s; }
        else if (*s >= 0xc2 && *s <= 0xdf) { n = 2; code = *s & 31; }
        else if (*s >= 0xe0 && *s <= 0xef) { n = 3; code = *s & 15; }
        else if (*s >= 0xf0 && *s <= 0xf4) { n = 4; code = *s & 7; }
        else return false;
        for (unsigned i = 1; i < n; ++i) {
            if ((s[i] & 0xc0) != 0x80) return false;
            code = (code << 6) | (s[i] & 63);
        }
        if ((n == 3 && code < 0x800) || (n == 4 && code < 0x10000) ||
            (code >= 0xd800 && code <= 0xdfff) || code > 0x10ffff) return false;
        if (used + n >= capacity) break;
        if (code <= 32 || (code >= 0x7f && code <= 0x9f) ||
            (code >= 0x2028 && code <= 0x202e) || (code >= 0x2066 && code <= 0x2069)) {
            if (used) dest[used++] = ' ';
        } else {
            memcpy(dest + used, s, n);
            used += n;
        }
        s += n;
    }
    while (used && dest[used-1] == ' ') --used;
    memset(dest + used, 0, capacity - used);
    return used > 0;
}

static bool valid_row(const PairedDevices *list, size_t i) {
    const PairedDevice *row = &list->items[i];
    char clean[sizeof row->name];
    return device_id_valid(row->id) && (!i || strcmp(list->items[i-1].id, row->id) < 0) &&
           row->flags <= 255 && memchr(row->name, 0, sizeof row->name) &&
           device_copy_name(clean, sizeof clean, row->name) && !strcmp(clean, row->name);
}

static bool decimal(char **input, char separator, unsigned limit, unsigned *value) {
    char *p = *input;
    if (*p < '0' || *p > '9' || (*p == '0' && p[1] != separator)) return false;
    unsigned v = 0;
    while (*p >= '0' && *p <= '9') {
        v = v * 10 + (*p++ - '0');
        if (v > limit) return false;
    }
    if (*p != separator) return false;
    *value = v;
    *input = p + 1;
    return true;
}

bool devices_read(const char *path, PairedDevices *out) {
    if (!path || !out) return false;
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) return false;
    struct stat st;
    char data[32 + DEVICE_LIMIT * (DEVICE_ID_SIZE + 4 + sizeof out->items[0].name)];
    bool ok = !fstat(fd, &st) && S_ISREG(st.st_mode) && st.st_size > 0 &&
              st.st_size < (off_t)sizeof data && read(fd, data, st.st_size) == st.st_size;
    close(fd);
    if (!ok || memchr(data, 0, st.st_size)) return false;
    data[st.st_size] = 0;
    if (strncmp(data, "v2 ", 3)) return false;
    char *adapter = data + 3, *p = strchr(adapter, ' ');
    if (!p) return false;
    *p++ = 0;
    unsigned ready, count;
    if (!device_adapter_valid(adapter) || !decimal(&p, ' ', 1, &ready) ||
        !decimal(&p, '\n', DEVICE_LIMIT, &count)) return false;
    PairedDevices result = {.ready = ready, .count = count};
    strcpy(result.adapter, adapter);
    for (size_t i = 0; i < count; ++i) {
        PairedDevice *row = &result.items[i];
        char *sep = strchr(p, ' ');
        if (!sep || sep - p != DEVICE_ID_SIZE - 1) return false;
        memcpy(row->id, p, DEVICE_ID_SIZE - 1);
        p = sep + 1;
        if (!decimal(&p, ' ', 255, &row->flags)) return false;
        char *end = strchr(p, '\n');
        if (!end || (size_t)(end - p) >= sizeof row->name) return false;
        memcpy(row->name, p, end - p);
        if (!valid_row(&result, i)) return false;
        p = end + 1;
    }
    if (*p) return false;
    *out = result;
    return true;
}

#ifndef DEVICES_VIEW_ONLY
#include "rootd_reconnect.h"

bool devices_publish(const char *path, const PairedDevices *list, gid_t group) {
    if (!path || !list || !device_adapter_valid(list->adapter) || list->count > DEVICE_LIMIT) return false;
    for (size_t i = 0; i < list->count; ++i)
        if (!valid_row(list, i)) return false;

    char *tmp;
    if (asprintf(&tmp, "%s.XXXXXX", path) < 0) return false;
    int fd = mkostemp(tmp, O_CLOEXEC);
    if (fd < 0) { free(tmp); return false; }
    bool ok = dprintf(fd, "v2 %s %u %zu\n", list->adapter, (unsigned)list->ready, list->count) > 0;
    for (size_t i = 0; ok && i < list->count; ++i) {
        const PairedDevice *row = &list->items[i];
        ok = dprintf(fd, "%s %u %s\n", row->id, row->flags, row->name) > 0;
    }
    if (ok) ok = !fchown(fd, (uid_t)-1, group) && !fchmod(fd, 0640);
    if (close(fd)) ok = false;
    if (ok) ok = !rename(tmp, path);
    if (!ok) unlink(tmp);
    free(tmp);
    return ok;
}

static bool phone_service(DBusMessageIter *value) {
    if (dbus_message_iter_get_element_type(value) != DBUS_TYPE_STRING) return false;
    DBusMessageIter items;
    dbus_message_iter_recurse(value, &items);
    while (dbus_message_iter_get_arg_type(&items) == DBUS_TYPE_STRING) {
        const char *uuid;
        dbus_message_iter_get_basic(&items, &uuid);
        if (!strcasecmp(uuid, PHONE_IAP_UUID)) return true;
        dbus_message_iter_next(&items);
    }
    return false;
}

static bool paired_phone(DBusMessageIter props, const AllplayAdapter *adapter,
                         const char *id, PairedDevice *row) {
    const char *alias = NULL, *name = NULL;
    bool paired = false, icon = false;
    dbus_uint32_t cod = 0;
    row->flags = DEVICE_BLOCKED;  // Unknown policy never enables a connection.
    for (; dbus_message_iter_get_arg_type(&props) == DBUS_TYPE_DICT_ENTRY;
         dbus_message_iter_next(&props)) {
        DBusMessageIter pair, value;
        const char *key;
        dbus_message_iter_recurse(&props, &pair);
        dbus_message_iter_get_basic(&pair, &key);
        dbus_message_iter_next(&pair);
        dbus_message_iter_recurse(&pair, &value);
        int type = dbus_message_iter_get_arg_type(&value);
        if (!strcmp(key, "Adapter")) {
            const char *path;
            if (type != DBUS_TYPE_OBJECT_PATH) return false;
            dbus_message_iter_get_basic(&value, &path);
            if (strcmp(path, adapter->path)) return false;
        } else if (type == DBUS_TYPE_BOOLEAN) {
            dbus_bool_t b;
            dbus_message_iter_get_basic(&value, &b);
            if (!strcmp(key, "Paired")) paired = b;
            else if (!strcmp(key, "Bonded") && !b) return false;
            else if (!strcmp(key, "Blocked") && !b) row->flags &= ~DEVICE_BLOCKED;
            else if (!strcmp(key, "Connected") && b) row->flags |= DEVICE_CONNECTED;
        } else if (type == DBUS_TYPE_STRING) {
            const char *s;
            dbus_message_iter_get_basic(&value, &s);
            if (!strcmp(key, "Alias")) alias = s;
            else if (!strcmp(key, "Name")) name = s;
            else if (!strcmp(key, "Icon")) icon = !strcmp(s, "phone");
        } else if (!strcmp(key, "Class") && type == DBUS_TYPE_UINT32) {
            dbus_message_iter_get_basic(&value, &cod);
        } else if (!strcmp(key, "UUIDs") && type == DBUS_TYPE_ARRAY && phone_service(&value)) {
            row->flags |= DEVICE_IAP;
        }
    }
    if (!paired || ((cod & 0x1f00) != 0x0200 && !icon && (cod || !(row->flags & DEVICE_IAP))))
        return false;
    strcpy(row->id, id);
    if (!device_copy_name(row->name, sizeof row->name, alias) && !device_copy_name(row->name, sizeof row->name, name)) {
        strcpy(row->name, id);
        for (size_t i = 2; i < DEVICE_ID_SIZE - 1; i += 3) row->name[i] = ':';
    }
    return true;
}

static const char *id_on_adapter(const AllplayAdapter *adapter, const char *path) {
    if (!adapter || !adapter->path[0] || !path) return NULL;
    size_t len = strlen(adapter->path);
    if (strncmp(path, adapter->path, len) || strncmp(path + len, "/dev_", 5)) return NULL;
    const char *id = path + len + 5;
    return device_id_valid(id) ? id : NULL;
}

bool device_on_adapter(const AllplayAdapter *adapter, const char *path) {
    return id_on_adapter(adapter, path) != NULL;
}

// The kernel can assign a previously used hci index to a different controller.
// Check Adapter1 and Device1 against the same GetManagedObjects reply.
static bool adapter_matches(DBusMessageIter props, const AllplayAdapter *adapter) {
    bool found = false;
    for (; dbus_message_iter_get_arg_type(&props) == DBUS_TYPE_DICT_ENTRY;
         dbus_message_iter_next(&props)) {
        DBusMessageIter pair, value;
        const char *key, *address;
        dbus_message_iter_recurse(&props, &pair);
        dbus_message_iter_get_basic(&pair, &key);
        if (strcmp(key, "Address")) continue;
        dbus_message_iter_next(&pair);
        dbus_message_iter_recurse(&pair, &value);
        if (found || dbus_message_iter_get_arg_type(&value) != DBUS_TYPE_STRING) return false;
        dbus_message_iter_get_basic(&value, &address);
        char normalized[18];
        if (!allplay_normalize_address(address, normalized) || strcmp(adapter->address, normalized))
            return false;
        found = true;
    }
    return found;
}

bool devices_parse(DBusMessage *reply, PairedDevices *out, const AllplayAdapter *adapter) {
    if (!out || !reply || !adapter || !device_adapter_valid(adapter->address) ||
        dbus_message_get_type(reply) != DBUS_MESSAGE_TYPE_METHOD_RETURN ||
        !dbus_message_has_signature(reply, "a{oa{sa{sv}}}") ||
        (adapter->owner[0] && !dbus_message_has_sender(reply, adapter->owner))) return false;
    PairedDevices result = {0};
    bool verified = false;
    DBusMessageIter args, objects;
    dbus_message_iter_init(reply, &args);
    dbus_message_iter_recurse(&args, &objects);
    for (; dbus_message_iter_get_arg_type(&objects) == DBUS_TYPE_DICT_ENTRY;
         dbus_message_iter_next(&objects)) {
        DBusMessageIter entry, interfaces;
        const char *path;
        dbus_message_iter_recurse(&objects, &entry);
        dbus_message_iter_get_basic(&entry, &path);
        bool controller = !strcmp(path, adapter->path);
        const char *id = id_on_adapter(adapter, path);
        if (!controller && !id) continue;
        dbus_message_iter_next(&entry);
        dbus_message_iter_recurse(&entry, &interfaces);
        for (; dbus_message_iter_get_arg_type(&interfaces) == DBUS_TYPE_DICT_ENTRY;
             dbus_message_iter_next(&interfaces)) {
            DBusMessageIter iface, props;
            const char *key;
            dbus_message_iter_recurse(&interfaces, &iface);
            dbus_message_iter_get_basic(&iface, &key);
            if (strcmp(key, controller ? "org.bluez.Adapter1" : "org.bluez.Device1")) continue;
            dbus_message_iter_next(&iface);
            dbus_message_iter_recurse(&iface, &props);
            if (controller) {
                if (verified || !adapter_matches(props, adapter)) return false;
                verified = true;
                continue;
            }
            PairedDevice row = {0};
            if (!paired_phone(props, adapter, id, &row)) continue;
            // Keep paging stable when BlueZ changes enumeration order.
            size_t i = 0;
            while (i < result.count && strcmp(result.items[i].id, id) < 0) ++i;
            if (i < result.count && !strcmp(result.items[i].id, id)) return false;
            if (i == DEVICE_LIMIT) continue;
            if (result.count < DEVICE_LIMIT) ++result.count;
            memmove(&result.items[i+1], &result.items[i], (result.count - i - 1) * sizeof row);
            result.items[i] = row;
        }
    }
    if (!verified) return false;
    strcpy(result.adapter, adapter->address);
    *out = result;
    return true;
}
#endif
