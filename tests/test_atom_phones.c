// A private in-process com.tesla.BluetoothStack. No system bus or /run writes.
#define _GNU_SOURCE
#include "atom/radio.h"
#include "rootd_iap2.h"
#include "rootd_state.h"
#include <assert.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#define ADAPTER "01:02:03:04:05:06"
#define PHONE "A1_B2_C3_D4_E5_F6"
static const char *owner = ":1.42", *raw = "a1b2c3d4e5f6";
static dbus_bool_t paired;
static int started, stopped, requests;
static bool duplicate, mismatch;
static AtomStack stack;
static DBusConnection *bus;
static int receiver = RX_IDLE, stream = -1;

int rootd_wifi_tcu(void) { return 0; }
unsigned rootd_control_pending(void) { return 0; }
bool rootd_control_phone_pending(void) { return false; }
bool __wrap_allplay_publish_address(const char *path, const char *addr, gid_t group) {
    return !strcmp(path, ADAPTER_ADDRESS_PATH) && !strcmp(addr, ADAPTER) && group == getegid();
}
void rootd_iap2_reap(void) {}
void rootd_iap2_stop(void) { assert(stream < 0); }
int rootd_iap2_receiver_state(void) { return receiver; }
bool rootd_iap2_busy(void) { return stream >= 0; }
bool rootd_iap2_connect(const char *profile, const char *id, int fd) {
    assert(!strcmp(profile, "bsa/phone") && !strcmp(id, PHONE) && stream < 0);
    char data;
    assert(read(fd, &data, 1) == 1 && data == 'X'); // readiness byte was consumed separately
    stream = fd;
    return true;
}
void rootd_iap2_disconnect(const char *profile, const char *id) {
    assert(!profile && !id);
    if (stream >= 0) close(stream);
    stream = -1;
}

DBusMessage *__wrap_dbus_connection_send_with_reply_and_block(DBusConnection *conn,
                                            DBusMessage *q, int timeout, DBusError *err) {
    assert(bus == conn && timeout == 500 && !err && !dbus_message_get_auto_start(q));
    assert(dbus_message_has_path(q, "/BluetoothStack"));
    dbus_message_set_serial(q, 1);
    DBusMessage *r = dbus_message_new_method_return(q);
    assert(r && dbus_message_set_sender(r, owner));
    const char *name = dbus_message_get_member(q);
    if (!strcmp(name, "Get")) {
        const char *interface, *key;
        assert(dbus_message_get_args(q, NULL, DBUS_TYPE_STRING, &interface, DBUS_TYPE_STRING, &key,
                                     DBUS_TYPE_INVALID));
        assert(!strcmp(interface, "com.tesla.BluetoothStack"));
        DBusMessageIter it, var, arr;
        dbus_message_iter_init_append(r, &it);
        if (!strcmp(key, "adapterAddress")) {
            const char *address = ADAPTER;
            assert(dbus_message_iter_open_container(&it, DBUS_TYPE_VARIANT, "s", &var));
            assert(dbus_message_iter_append_basic(&var, DBUS_TYPE_STRING, &address));
        } else {
            assert(!strcmp(key, "deviceIds"));
            assert(dbus_message_iter_open_container(&it, DBUS_TYPE_VARIANT, "as", &var));
            assert(dbus_message_iter_open_container(&var, DBUS_TYPE_ARRAY, "s", &arr));
            assert(dbus_message_iter_append_basic(&arr, DBUS_TYPE_STRING, &raw));
            const char *other = "A1:B2:C3:D4:E5:F6";
            if (duplicate) assert(dbus_message_iter_append_basic(&arr, DBUS_TYPE_STRING, &other));
            assert(dbus_message_iter_close_container(&var, &arr));
        }
        assert(dbus_message_iter_close_container(&it, &var));
    } else {
        assert(dbus_message_has_destination(q, owner));
        if (!strcmp(name, "startDiscovery")) ++started;
        else if (!strcmp(name, "stopDiscovery")) ++stopped;
        else {
            const char *arg;
            assert(dbus_message_get_args(q, NULL, DBUS_TYPE_STRING, &arg, DBUS_TYPE_INVALID));
            assert(!strcmp(arg, raw));
            if (!strcmp(name, "pairDevice")) ++requests;
            else if (!strcmp(name, "devicePaired"))
                assert(dbus_message_append_args(r, DBUS_TYPE_BOOLEAN, &paired, DBUS_TYPE_INVALID));
            else {
                const char *value;
                if (!strcmp(name, "deviceType")) value = "phone";
                else if (!strcmp(name, "deviceName")) value = "Test\nPhone";
                else {
                    assert(!strcmp(name, "deviceAddress"));
                    value = mismatch ? ADAPTER : raw;
                }
                assert(dbus_message_append_args(r, DBUS_TYPE_STRING, &value, DBUS_TYPE_INVALID));
            }
        }
    }
    return r;
}

static const char *tick(long long now, PairAction op, bool ready) {
    PairCommand cmd = {.adapter=ADAPTER, .id=PHONE, .action=op};
    return atom_phones(bus, &stack, getegid(), now, &cmd, NULL, ready, NULL, false);
}

static void handoff(void) {
    struct sockaddr_un server = {.sun_family=AF_UNIX, .sun_path=ATOM_BSA_SOCKET};
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    assert(fd >= 0 && !bind(fd, (struct sockaddr *)&server, sizeof server));
    char address[18];
    assert(atom_online(bus, getegid(), address) && !strcmp(address, ADAPTER));
    atom_tick(bus, getegid(), 2000, false, NULL, NULL);
    assert(atom_reap() && stream < 0);
    for (int i=0; i<200 && stream < 0; ++i) {
        atom_tick(bus, getegid(), 3000+i*10, true, NULL, NULL);
        usleep(10000);
    }
    assert(stream >= 0 && !atom_reap());
    receiver = RX_CONNECTING;
    atom_tick(bus, getegid(), 5100, true, NULL, NULL);
    assert(stream >= 0);
    receiver = RX_ACTIVE;
    atom_tick(bus, getegid(), 5200, true, NULL, NULL);
    assert(stream >= 0);
    atom_tick(bus, getegid(), 605200, true, NULL, NULL);
    assert(stream >= 0 && !atom_reap());
    receiver = RX_STALE;
    atom_tick(bus, getegid(), 605300, true, NULL, NULL);
    assert(stream >= 0);
    receiver = RX_IDLE;
    atom_tick(bus, getegid(), 605400, true, NULL, NULL);
    assert(stream < 0);
    for (int i=0; i<200 && !atom_reap(); ++i) usleep(10000);
    assert(atom_reap());
    atom_tick(bus, getegid(), 605500, true, NULL, NULL);
    assert(atom_reap());
    assert(!unlink(ATOM_BSA_SOCKET) && !atom_online(bus, getegid(), address));
    close(fd);
    atom_off(bus);
}

int main(int argc, char **argv) {
    alarm(10);
    if (argc == 2 && !strcmp(argv[1], "--atom-link")) {
        const unsigned char expected[] = {0xa1, 0xb2, 0xc3, 0xd4, 0xe5, 0xf6};
        unsigned char bytes[6];
        assert(recv(3, bytes, 6, MSG_WAITALL) == 6 && !memcmp(bytes, expected, 6));
        assert(write(3, "RX", 2) == 2);
        assert(!read(3, bytes, 1));
        return 0;
    }
    assert(atom_cpu("vendor_id : GenuineIntel\nmodel name : Intel(R) Atom(TM) Processor A3950 @ 1.60GHz\n"));
    assert(!atom_cpu("vendor_id : AuthenticAMD\nmodel name : AMD Ryzen\n"));
    assert(!atom_cpu("vendor_id : GenuineIntel\nmodel name : Atom A39500\n"));
    assert(!atom_cpu("vendor_id : GenuineIntel\nmodel name : Core i7\nother: Atom A3950\n"));
    char path[] = "/tmp/atom-phones-XXXXXX";
    assert(mkdtemp(path) && !chdir(path));
    RootdState state;
    RootdRadios radio = {HCI_BSA, ADAPTER_FRONT, WIFI_READY};
    rootd_state_publish(1, 1, 0, radio, -1, SIM_SHARE_OFF, false);
    assert(rootd_state_read(NULL, &state) && state.radios.hci == HCI_BSA);
    radio.role = ADAPTER_REAR;
    rootd_state_publish(1, 1, 0, radio, -1, SIM_SHARE_OFF, false);
    assert(rootd_state_read(NULL, &state) && state.radios.role == ADAPTER_FRONT);
    assert(!unlink("allplay-rootd.state"));
    bus = (DBusConnection *)&stack;
    assert(atom_stack(bus, &stack) && !strcmp(stack.address, ADAPTER));
    paired = TRUE;
    assert(!tick(1, PAIR_NONE, true)); // factory bonds are not auto-enrolled
    paired = FALSE;
    assert(!tick(2, PAIR_DISCOVER, false));
    PairedDevices shown;
    assert(devices_read("pairing", &shown) && shown.ready && shown.count == 1);
    assert(!strcmp(shown.items[0].name, "Test Phone") && !strcmp(shown.items[0].id, PHONE));
    assert(!tick(3, PAIR_SELECT, false) && requests == 1);
    assert(!tick(4, PAIR_CANCEL, true) && !atom_searching() && stopped == 1);
    assert(!tick(5, PAIR_DISCOVER, true));
    mismatch = true;
    assert(!tick(6, PAIR_SELECT, true) && requests == 1 && stopped == 2);
    mismatch = false;
    assert(!tick(7, PAIR_DISCOVER, true));
    assert(!tick(8, PAIR_SELECT, true) && requests == 2);
    paired = TRUE;
    assert(!tick(9, PAIR_NONE, true) && !tick(1508, PAIR_NONE, true));
    assert(!tick(1509, PAIR_NONE, false) && !atom_searching());
    assert(started == 3 && stopped == 3 && access("pairing", F_OK));
    const char *id = tick(1510, PAIR_NONE, true);
    assert(id && !strcmp(id, PHONE) && atom_phone_bonded(bus, &stack, id));
    handoff();
    assert(tick(1511, PAIR_NONE, true));
    duplicate = true;
    assert(!tick(1512, PAIR_NONE, true) && access("devices", F_OK));
    duplicate = false;
    paired = FALSE;
    assert(!tick(1513, PAIR_NONE, true));
    assert(devices_read("devices", &shown) && (shown.items[0].flags & DEVICE_BLOCKED));
    paired = TRUE;
    DeviceCommand forget = {.adapter=ADAPTER, .id=PHONE, .forget=true};
    assert(!atom_phones(bus, &stack, getegid(), 1514, NULL, &forget, true, NULL, false));
    assert(paired && access("saved", F_OK));
    assert(!tick(1515, PAIR_DISCOVER, true));
    owner = ":1.43";
    assert(!tick(1516, PAIR_SELECT, true) && !atom_searching() && stopped == 3);
    atom_phones_close(bus, &stack);
    assert(!chdir("/") && !rmdir(path));
}
