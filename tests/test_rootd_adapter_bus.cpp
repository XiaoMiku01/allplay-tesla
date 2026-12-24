// A private BlueZ service exercises the policy read/modify/write sequence.
// No management socket, controller or system bus is used.
#include "rootd_adapter.h"
#include "rootd_reconnect.h"
#include "test_rootd_bluez.h"
#include <vector>

namespace {
using Services = std::vector<std::string>;
constexpr auto media = "0000110a-0000-1000-8000-00805f9b34fb";
constexpr auto vendor = "12345678-9012-3456-7890-abcdef012345";
constexpr auto upperCarPlay = "EC884348-CD41-40A2-9727-575D50BF1FD3";
constexpr auto nativeStack = "com.tesla.BluetoothStack";

struct Dict : DBusMessageIter {
    DBusMessageIter &parent;
    Dict(DBusMessageIter &p, int type, const char *sig = nullptr) : parent(p) {
        CHECK(dbus_message_iter_open_container(&parent, type, sig, this));
    }
    ~Dict() { CHECK(dbus_message_iter_close_container(&parent, this)); }
    void put(int type, const void *value) { CHECK(dbus_message_iter_append_basic(this, type, value)); }
    template<class T> void prop(const char *name, const char *sig, T value) {
        Dict item(*this, DBUS_TYPE_DICT_ENTRY);
        item.put(DBUS_TYPE_STRING, &name);
        Dict variant(item, DBUS_TYPE_VARIANT, sig);
        variant.put(*sig, &value);
    }
};

template<class Fill> void object(Dict &objects, const char *path, const char *iface, Fill fill) {
    Dict item(objects, DBUS_TYPE_DICT_ENTRY);
    item.put(DBUS_TYPE_OBJECT_PATH, &path);
    Dict interfaces(item, DBUS_TYPE_ARRAY, "{sa{sv}}");
    Dict entry(interfaces, DBUS_TYPE_DICT_ENTRY);
    entry.put(DBUS_TYPE_STRING, &iface);
    Dict props(entry, DBUS_TYPE_ARRAY, "{sv}");
    fill(props);
}

struct AdapterBus : Bluez {
    DBusConnection *caller = connectBus(), *replacement = connectBus();
    AllplayAdapter adapter = testAdapter;
    const char *address = "02:00:00:ab:cd:01";
    const char *addressError = nullptr;
    Services current, written;
    enum class Fault { None, ReadDenied, WrongType, WriteDenied, BadReply, ReplaceOwner };
    Fault fault = Fault::None;
    unsigned reads = 0, writes = 0;
    const char *nativeMac = testAdapter.address, *hw = "4025", *sw = "5.77";
    dbus_bool_t abnormal = false, powered = true, scanning = false;
    dbus_bool_t phone = false, mediaActive = false, connected = false;
    bool missingConnection = false, missingAdapter = false;

    AdapterBus() { std::strcpy(adapter.owner, dbus_bus_get_unique_name(bus)); }
    ~AdapterBus() { closeBus(replacement); closeBus(caller); }

    void adapterProps(Dict &props) {
        props.prop("Address", "s", address);
        props.prop("Powered", "b", powered);
        props.prop("Discovering", "b", scanning);
    }

    DBusMessage *getAll(DBusMessage *m) {
        const char *iface;
        CHECK(!dbus_message_get_auto_start(m));
        CHECK(dbus_message_get_args(m, nullptr, DBUS_TYPE_STRING, &iface, DBUS_TYPE_INVALID));
        auto *reply = dbus_message_new_method_return(m);
        CHECK(reply);
        DBusMessageIter args;
        dbus_message_iter_init_append(reply, &args);
        Dict props(args, DBUS_TYPE_ARRAY, "{sv}");
        if (!std::strcmp(iface, nativeStack)) {
            CHECK(dbus_message_has_path(m, "/BluetoothStack") && dbus_message_has_destination(m, nativeStack));
            props.prop("adapterAddress", "s", nativeMac);
            props.prop("adapterSoftwareVersion", "s", sw);
            if (hw) props.prop("adapterHardwareVersion", "s", hw);
            props.prop("adapterAbnormal", "b", abnormal);
            props.prop("phoneConnected", "b", phone);
            props.prop("mediaplayerConnected", "b", mediaActive);
        } else {
            CHECK(!std::strcmp(iface, "org.bluez.Adapter1") &&
                  dbus_message_has_path(m, adapter.path) && dbus_message_has_destination(m, bluez));
            adapterProps(props);
        }
        return reply;
    }

    DBusMessage *inventory(DBusMessage *m) {
        CHECK(dbus_message_has_path(m, "/") && dbus_message_has_destination(m, bluez));
        CHECK(!dbus_message_get_auto_start(m));
        if (fault == Fault::ReadDenied)
            return dbus_message_new_error(m, DBUS_ERROR_ACCESS_DENIED, "mock enumeration denied");
        auto *reply = dbus_message_new_method_return(m);
        CHECK(reply);
        if (fault == Fault::BadReply) return reply;
        DBusMessageIter args;
        dbus_message_iter_init_append(reply, &args);
        Dict objects(args, DBUS_TYPE_ARRAY, "{oa{sa{sv}}}");
        if (adapter.role == ADAPTER_FRONT) {
            // A connected device on hci120 does not belong to the monitored hci12.
            object(objects, "/org/bluez/hci120/dev_02_00_00_00_00_02", "org.bluez.Device1", [](Dict &p) {
                p.prop("Adapter", "o", "/org/bluez/hci120");
                p.prop("Connected", "b", dbus_bool_t(true));
            });
            object(objects, device, "org.bluez.Device1", [&](Dict &p) {
                p.prop("Adapter", "o", adapter.path);
                p.prop("Paired", "b", dbus_bool_t(false));
                if (!missingConnection) p.prop("Connected", "b", connected);
            });
            if (!missingAdapter)
                object(objects, adapter.path, "org.bluez.Adapter1", [&](Dict &p) { adapterProps(p); });
        }
        return reply;
    }

    DBusMessage *getProperty(DBusConnection *service, DBusMessage *m) {
        const char *iface, *name;
        CHECK(dbus_message_has_signature(m, "ss") &&
              dbus_message_get_args(m, nullptr, DBUS_TYPE_STRING, &iface,
                                    DBUS_TYPE_STRING, &name, DBUS_TYPE_INVALID));
        const bool policy = !std::strcmp(name, "ServiceAllowList");
        if (policy) {
            CHECK(service == bus && !std::strcmp(iface, "org.bluez.AdminPolicyStatus1"));
            CHECK(dbus_message_has_destination(m, adapter.owner));
            ++reads;
            if (fault == Fault::ReadDenied)
                return dbus_message_new_error(m, DBUS_ERROR_ACCESS_DENIED, "mock read denied");
            if (fault == Fault::ReplaceOwner) {
                // Keep the old service connected. Its policy reply is now stale.
                CHECK(dbus_bus_release_name(bus, bluez, nullptr) == DBUS_RELEASE_NAME_REPLY_RELEASED);
                CHECK(dbus_bus_request_name(replacement, bluez, DBUS_NAME_FLAG_DO_NOT_QUEUE, nullptr) ==
                      DBUS_REQUEST_NAME_REPLY_PRIMARY_OWNER);
            }
        } else {
            CHECK(!std::strcmp(iface, "org.bluez.Adapter1") && !std::strcmp(name, "Address"));
            CHECK(dbus_message_has_destination(m, bluez));
            if (addressError) return dbus_message_new_error(m, addressError, "mock address error");
        }
        auto *reply = dbus_message_new_method_return(m);
        CHECK(reply);
        DBusMessageIter args, variant, array;
        dbus_message_iter_init_append(reply, &args);
        if (policy && fault != Fault::WrongType) {
            CHECK(dbus_message_iter_open_container(&args, DBUS_TYPE_VARIANT, "as", &variant));
            CHECK(dbus_message_iter_open_container(&variant, DBUS_TYPE_ARRAY, "s", &array));
            for (const auto &uuid : current) {
                const char *s = uuid.c_str();
                CHECK(dbus_message_iter_append_basic(&array, DBUS_TYPE_STRING, &s));
            }
            CHECK(dbus_message_iter_close_container(&variant, &array));
        } else {
            CHECK(dbus_message_iter_open_container(&args, DBUS_TYPE_VARIANT, "s", &variant));
            CHECK(dbus_message_iter_append_basic(&variant, DBUS_TYPE_STRING, &address));
        }
        CHECK(dbus_message_iter_close_container(&args, &variant));
        return reply;
    }

    DBusMessage *setPolicy(DBusConnection *service, DBusMessage *m) {
        CHECK(service == bus && dbus_message_has_destination(m, adapter.owner));
        CHECK(dbus_message_is_method_call(m, "org.bluez.AdminPolicySet1", "SetServiceAllowList"));
        DBusMessageIter args, array;
        CHECK(dbus_message_has_signature(m, "as") && dbus_message_iter_init(m, &args));
        dbus_message_iter_recurse(&args, &array);
        ++writes;
        written.clear();
        while (dbus_message_iter_get_arg_type(&array) == DBUS_TYPE_STRING) {
            written.emplace_back(get<const char *>(array, DBUS_TYPE_STRING));
            dbus_message_iter_next(&array);
        }
        if (fault == Fault::WriteDenied)
            return dbus_message_new_error(m, DBUS_ERROR_ACCESS_DENIED, "mock write denied");
        auto *reply = dbus_message_new_method_return(m);
        CHECK(reply);
        if (fault == Fault::BadReply)
            CHECK(dbus_message_append_args(reply, DBUS_TYPE_STRING, &address, DBUS_TYPE_INVALID));
        return reply;
    }

    template<class Run> void serveAdapter(Run operation) {
        std::atomic<bool> done{false};
        std::thread service([&] {
            while (!done) {
                for (auto *c : {bus, replacement}) {
                    CHECK(dbus_connection_read_write(c, 2));
                    while (auto *m = dbus_connection_pop_message(c)) {
                        if (dbus_message_get_type(m) == DBUS_MESSAGE_TYPE_METHOD_CALL) {
                            CHECK(dbus_message_has_sender(m, dbus_bus_get_unique_name(caller)));
                            const bool query = dbus_message_is_method_call(m,
                                "org.freedesktop.DBus.ObjectManager", "GetManagedObjects");
                            const bool all = dbus_message_is_method_call(m, DBUS_INTERFACE_PROPERTIES, "GetAll");
                            CHECK(query || all || dbus_message_has_path(m, adapter.path));
                            auto *reply = query ? inventory(m) : all ? getAll(m) :
                                dbus_message_is_method_call(m, DBUS_INTERFACE_PROPERTIES, "Get")
                                    ? getProperty(c, m) : setPolicy(c, m);
                            CHECK(reply && dbus_connection_send(c, reply, nullptr));
                            dbus_message_unref(reply);
                            dbus_connection_flush(c);
                        }
                        dbus_message_unref(m);
                    }
                }
            }
        });
        operation();
        done = true;
        service.join();
    }

    void live(int expected) {
        serveAdapter([&] { CHECK(rootd_adapter_live(caller, &adapter) == expected); });
    }

    void front(FrontFirmware expected, bool idle) {
        serveAdapter([&] {
            CHECK(rootd_adapter_front_firmware(caller, &adapter) == expected);
            CHECK(rootd_adapter_front_idle(caller, &adapter) == idle);
        });
    }

    void testFront() {
        front(FRONT_FW_UNKNOWN, false); // rear
        adapter.role = ADAPTER_FRONT;
        front(FRONT_FW_UNKNOWN, false); // stack not running
        CHECK(dbus_bus_request_name(bus, nativeStack, DBUS_NAME_FLAG_DO_NOT_QUEUE, nullptr) ==
              DBUS_REQUEST_NAME_REPLY_PRIMARY_OWNER);
        front(FRONT_FW_COLD, true);
        for (auto *busy : {&phone, &mediaActive, &scanning, &connected}) {
            *busy = true;
            front(FRONT_FW_COLD, false);
            *busy = false;
        }
        missingConnection = true;
        front(FRONT_FW_COLD, false);
        missingConnection = false;
        missingAdapter = true;
        front(FRONT_FW_COLD, false);
        missingAdapter = false;
        for (auto invalid : {Fault::ReadDenied, Fault::BadReply}) {
            fault = invalid;
            front(FRONT_FW_COLD, false);
        }
        fault = Fault::None;
        nativeMac = "02:00:00:AB:CD:03";
        front(FRONT_FW_UNKNOWN, false);
        nativeMac = testAdapter.address;
        address = "02:00:00:AB:CD:02";
        front(FRONT_FW_UNKNOWN, false);
        address = testAdapter.address;
        abnormal = true;
        front(FRONT_FW_UNKNOWN, false);
        abnormal = false;
        powered = false;
        front(FRONT_FW_UNKNOWN, false);
        powered = true;
        sw = "5.78";
        front(FRONT_FW_UNKNOWN, false);
        sw = "5.77";
        hw = nullptr;
        front(FRONT_FW_UNKNOWN, false);
        hw = "4025x";
        front(FRONT_FW_UNKNOWN, false);
        hw = "19776";
        front(FRONT_FW_WARM, true);
    }

    void find(int expected, Fault failure = Fault::None) {
        fault = failure;
        AllplayAdapter result = adapter;
        serveAdapter([&] { CHECK(rootd_adapter_find(caller, ADAPTER_UNKNOWN, nullptr, &result) == expected); });
        CHECK(!result.address[0] && !result.path[0]);
    }

    void policy(bool expected, unsigned expectedWrites, Fault failure = Fault::None) {
        fault = failure;
        reads = writes = 0;
        serveAdapter([&] { CHECK(rootd_adapter_services(caller, &adapter) == expected); });
        CHECK(reads == 1 && writes == expectedWrites);
    }
};
} // namespace

int main(int argc, char **argv) {
    if (!usePrivateBus(argc, argv)) return 2;
    AdapterBus b;
    b.find(-1, AdapterBus::Fault::ReadDenied);
    b.find(-1, AdapterBus::Fault::BadReply);
    b.find(0);
    b.live(1);
    b.addressError = DBUS_ERROR_UNKNOWN_OBJECT;
    b.live(0);
    b.addressError = DBUS_ERROR_ACCESS_DENIED;
    b.live(-1);
    b.addressError = nullptr;
    b.address = "00:00:00:00:00:00";
    b.live(0);
    b.address = testAdapter.address;
    b.policy(true, 0); // An empty allowlist permits all services.
    b.current = {media, vendor};
    b.policy(true, 1);
    CHECK(b.written == Services({media, vendor, CARPLAY_UUID, WIRELESS_IAP_UUID, PHONE_IAP_UUID}));
    b.current = {vendor, upperCarPlay, media};
    b.policy(true, 1);
    CHECK(b.written == Services({vendor, upperCarPlay, media, WIRELESS_IAP_UUID, PHONE_IAP_UUID}));
    b.current = b.written;
    b.policy(true, 0); // Already complete, including a mixed-case UUID.
    b.current = {media};
    using Fault = AdapterBus::Fault;
    b.policy(false, 0, Fault::ReadDenied);
    b.policy(false, 0, Fault::WrongType);
    b.policy(false, 1, Fault::WriteDenied);
    b.policy(false, 1, Fault::BadReply);
    b.address = "02:00:00:AB:CD:02";
    b.live(0);
    b.policy(false, 0);
    b.address = testAdapter.address;
    b.testFront();
    b.policy(false, 0, Fault::ReplaceOwner);
    b.live(0); // The replacement returns the same address but has a different bus name.
    b.front(FRONT_FW_UNKNOWN, false);
    std::puts("PASS BlueZ controller identity and service allowlist preservation");
}
