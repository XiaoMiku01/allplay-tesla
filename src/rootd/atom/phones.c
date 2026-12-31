// Use the native pairing UI and its single bond. Never read or import link keys.
#include "phones.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define STACK "com.tesla.BluetoothStack"
#define PATH "/BluetoothStack"
#ifdef ATOM_PHONES_TEST
#undef DEVICES_PATH
#undef PAIRING_PATH
#define DEVICES_PATH "devices"
#define PAIRING_PATH "pairing"
#define ATOM_PHONE_STORE "saved"
#else
#define ATOM_PHONE_STORE "/run/allplay-rootd.atom-phones"
#endif

static struct {
    bool started;
    long long until, confirmed;
    PairedDevices shown;
    char selected[18];
} search;
static PairedDevices enrolled;
static char preferred[18];

static DBusMessage *request(DBusConnection *bus, const char *owner, const char *method,
                            const char *arg, const char *signature) {
    if (!bus) return NULL;
    const char *iface = STACK;
    DBusMessage *m = dbus_message_new_method_call(owner, PATH,
        method ? STACK : DBUS_INTERFACE_PROPERTIES, method ? method : "Get");
    if (!m) return NULL;
    dbus_message_set_auto_start(m, FALSE);
    bool args = !arg || (method ?
        dbus_message_append_args(m, DBUS_TYPE_STRING, &arg, DBUS_TYPE_INVALID) :
        dbus_message_append_args(m, DBUS_TYPE_STRING, &iface, DBUS_TYPE_STRING, &arg, DBUS_TYPE_INVALID));
    DBusMessage *r = args ? dbus_connection_send_with_reply_and_block(bus, m, 500, NULL) : NULL;
    dbus_message_unref(m);
    if (r && (dbus_message_get_type(r) != DBUS_MESSAGE_TYPE_METHOD_RETURN ||
              !dbus_message_has_signature(r, signature) ||
              (owner[0] == ':' && !dbus_message_has_sender(r, owner)))) {
        dbus_message_unref(r);
        return NULL;
    }
    return r;
}

bool atom_stack(DBusConnection *bus, AtomStack *out) {
    *out = (AtomStack){0};
    DBusMessage *m = request(bus, STACK, NULL, "adapterAddress", "v");
    if (!m) return false;
    const char *sender = dbus_message_get_sender(m);
    DBusMessageIter it, value;
    dbus_message_iter_init(m, &it);
    dbus_message_iter_recurse(&it, &value);
    if (sender && sender[0] == ':' && strlen(sender) < sizeof out->owner &&
        dbus_message_iter_get_arg_type(&value) == DBUS_TYPE_STRING) {
        const char *addr;
        dbus_message_iter_get_basic(&value, &addr);
        if (allplay_normalize_address(addr, out->address)) strcpy(out->owner, sender);
    }
    dbus_message_unref(m);
    return out->owner[0] != 0;
}

static bool current(DBusConnection *bus, const AtomStack *s) {
    AtomStack live;
    return atom_stack(bus, &live) && !strcmp(live.address, s->address) && !strcmp(live.owner, s->owner);
}

static bool action(DBusConnection *bus, const AtomStack *s, const char *method, const char *arg) {
    if (!current(bus, s)) return false;
    DBusMessage *m = request(bus, s->owner, method, arg, "");
    if (!m) return false;
    dbus_message_unref(m);
    return true;
}

typedef struct { char raw[18], id[18]; } Native;
typedef struct { size_t count; Native rows[DEVICE_LIMIT]; } List;

static bool devices(DBusConnection *bus, const AtomStack *s, List *list) {
    *list = (List){0};
    DBusMessage *m = request(bus, s->owner, NULL, "deviceIds", "v");
    if (!m) return false;
    DBusMessageIter it, array, elem;
    dbus_message_iter_init(m, &it);
    dbus_message_iter_recurse(&it, &array);
    bool ok = dbus_message_iter_get_arg_type(&array) == DBUS_TYPE_ARRAY &&
              dbus_message_iter_get_element_type(&array) == DBUS_TYPE_STRING;
    if (ok) dbus_message_iter_recurse(&array, &elem);
    while (ok && dbus_message_iter_get_arg_type(&elem) == DBUS_TYPE_STRING) {
        const char *id;
        dbus_message_iter_get_basic(&elem, &id);
        char normalized[18];
        if (allplay_normalize_address(id, normalized) && strcmp(normalized, s->address)) {
            if (list->count == DEVICE_LIMIT) { ok = false; break; }
            for (int j = 2; j < 17; j += 3) normalized[j] = '_';
            for (size_t j = 0; j < list->count; ++j)
                if (!strcmp(normalized, list->rows[j].id)) ok = false;
            Native *row = &list->rows[list->count++];
            strcpy(row->id, normalized);
            strcpy(row->raw, id);
        }
        dbus_message_iter_next(&elem);
    }
    dbus_message_unref(m);
    return ok;
}

static int paired(DBusConnection *bus, const AtomStack *s, const char *raw) {
    DBusMessage *r = request(bus, s->owner, "deviceAddress", raw, "s");
    if (!r) return -1;
    const char *address;
    char actual[18], expected[18];
    bool match = dbus_message_get_args(r, NULL, DBUS_TYPE_STRING, &address, DBUS_TYPE_INVALID) &&
                 allplay_normalize_address(address, actual) &&
                 allplay_normalize_address(raw, expected) && !strcmp(actual, expected);
    dbus_message_unref(r);
    if (!match) return -1;
    r = request(bus, s->owner, "devicePaired", raw, "b");
    if (!r) return -1;
    dbus_bool_t b = FALSE;
    dbus_message_get_args(r, NULL, DBUS_TYPE_BOOLEAN, &b, DBUS_TYPE_INVALID);
    dbus_message_unref(r);
    return !!b;
}

static const char *native(const List *list, const char *id) {
    for (size_t i=0; i<list->count; ++i)
        if (!strcmp(list->rows[i].id, id)) return list->rows[i].raw;
    return NULL;
}

bool atom_phone_bonded(DBusConnection *bus, const AtomStack *s, const char *id) {
    List list;
    const char *raw = devices(bus, s, &list) ? native(&list, id) : NULL;
    return raw && paired(bus, s, raw) == 1 && current(bus, s);
}

static int compare(const void *x, const void *y) {
    return strcmp(((const PairedDevice *)x)->id, ((const PairedDevice *)y)->id);
}

static PairedDevice *find(PairedDevices *d, const char *id) {
    for (size_t i=0; i<d->count; ++i)
        if (!strcmp(d->items[i].id, id)) return &d->items[i];
    return NULL;
}

static void save(void) {
    if (!enrolled.count || !devices_publish(ATOM_PHONE_STORE, &enrolled, getegid()))
        unlink(ATOM_PHONE_STORE);
}

bool atom_searching(void) { return search.until != 0; }

static void finish(DBusConnection *bus, const AtomStack *s) {
    if (search.started) action(bus, s, "stopDiscovery", NULL);
    memset(&search, 0, sizeof search);
    unlink(PAIRING_PATH);
}

void atom_phones_close(DBusConnection *bus, const AtomStack *s) {
    finish(bus, s);
    unlink(DEVICES_PATH);
    memset(&enrolled, 0, sizeof enrolled);
    preferred[0] = 0;
}

static void discover(DBusConnection *bus, const AtomStack *s, const List *list, gid_t group,
                     long long now, const PairCommand *cmd) {
    PairAction op = cmd && !strcmp(cmd->adapter, s->address) ? cmd->action : PAIR_NONE;
    if (op == PAIR_CANCEL || (search.until && now >= search.until)) {
        finish(bus, s);
        return;
    }
    if (!search.until) {
        if (op != PAIR_DISCOVER) return;
        search.until = now + 90000;
        search.started = action(bus, s, "startDiscovery", NULL);
    }
    PairedDevices next = {.ready=true};
    strcpy(next.adapter, s->address);
    if (op == PAIR_SELECT && !search.selected[0]) {
        const char *raw = native(list, cmd->id);
        if (!raw || !find(&search.shown, cmd->id) || find(&enrolled, cmd->id))
            goto done;
        int state = paired(bus, s, raw);
        if (state < 0 || (!state && (!search.started || !action(bus, s, "pairDevice", raw))))
            goto done;
        strcpy(search.selected, cmd->id);
        search.until = now + 35000;
    }
    if (search.selected[0]) {
        const char *raw = native(list, search.selected);
        PairedDevice *choice = find(&search.shown, search.selected);
        if (!raw || !choice || enrolled.count == DEVICE_LIMIT) goto done;
        int state = paired(bus, s, raw);
        if (state < 0 || (search.confirmed && !state)) goto done;
        if (state && !search.confirmed) search.confirmed = now + 1500;
        if (state && now >= search.confirmed) {
            choice->flags = DEVICE_IAP;
            enrolled.items[enrolled.count++] = *choice;
            strcpy(preferred, choice->id);
            qsort(enrolled.items, enrolled.count, sizeof *enrolled.items, compare);
            save();
            goto done;
        }
        next.items[next.count++] = *choice;
        next.items[0].flags = DEVICE_CONNECTING;
        next.ready = false;
    } else {
        for (size_t i=0; i<list->count; ++i) {
            const Native *n = &list->rows[i];
            if (find(&enrolled, n->id)) continue;
            DBusMessage *r = request(bus, s->owner, "deviceType", n->raw, "s");
            if (!r) break;
            const char *str;
            dbus_message_get_args(r, NULL, DBUS_TYPE_STRING, &str, DBUS_TYPE_INVALID);
            bool phone = !strcmp(str, "phone");
            dbus_message_unref(r);
            if (!phone) continue;
            r = request(bus, s->owner, "deviceName", n->raw, "s");
            if (!r) break;
            dbus_message_get_args(r, NULL, DBUS_TYPE_STRING, &str, DBUS_TYPE_INVALID);
            PairedDevice *row = &next.items[next.count];
            if (device_copy_name(row->name, sizeof row->name, str)) {
                strcpy(row->id, n->id);
                ++next.count;
            }
            dbus_message_unref(r);
        }
        qsort(next.items, next.count, sizeof *next.items, compare);
    }
    if (!devices_publish(PAIRING_PATH, &next, group)) goto done;
    search.shown = next;
    return;
done:
    finish(bus, s);
}

const char *atom_phones(DBusConnection *bus, const AtomStack *s, gid_t group,
                        long long now, const PairCommand *pair, const DeviceCommand *cmd,
                        bool ready, const char *calling, bool active) {
    if (strcmp(enrolled.adapter, s->address)) {
        if (!devices_read(ATOM_PHONE_STORE, &enrolled) || strcmp(enrolled.adapter, s->address)) {
            enrolled = (PairedDevices){0};
            strcpy(enrolled.adapter, s->address);
        }
        preferred[0] = 0;
    }
    List list;
    if (!current(bus, s) || !devices(bus, s, &list)) {
        finish(bus, s);
        unlink(DEVICES_PATH);
        return NULL;
    }
    if (!calling && !active) discover(bus, s, &list, group, now, pair);
    else if (atom_searching()) finish(bus, s);
    if (cmd && !active && !strcmp(cmd->adapter, s->address)) {
        PairedDevice *row = find(&enrolled, cmd->id);
        if (row && cmd->forget) {
            size_t index = row - enrolled.items;
            memmove(row, row+1, (--enrolled.count - index) * sizeof *row);
            save();
        } else if (row && ready) strcpy(preferred, cmd->id);
    }
    PairedDevices shown = enrolled;
    shown.ready = ready && !search.until;
    const char *target = NULL;
    for (size_t i=0; i<shown.count; ++i) {
        PairedDevice *d = &shown.items[i];
        const char *raw = native(&list, d->id);
        int state = raw ? paired(bus, s, raw) : 0;
        d->flags = DEVICE_IAP;
        if (state != 1) d->flags |= DEVICE_BLOCKED;
        else if (!target || !strcmp(d->id, preferred)) target = enrolled.items[i].id;
        if (calling && !strcmp(calling, d->id))
            d->flags |= active ? DEVICE_ACTIVE : DEVICE_CONNECTING;
    }
    if (!devices_publish(DEVICES_PATH, &shown, group)) {
        unlink(DEVICES_PATH);
        return NULL;
    }
    return shown.ready ? target : NULL;
}
