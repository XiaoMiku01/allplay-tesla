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

struct AdapterBus : Bluez {
    DBusConnection *caller = connectBus(), *replacement = connectBus();
    AllplayAdapter adapter = testAdapter;
    const char *address = "02:00:00:ab:cd:01";
    const char *addressError = nullptr;
    Services current, written;
    enum class Fault { None, ReadDenied, WrongType, WriteDenied, BadReply, ReplaceOwner };
    Fault fault = Fault::None;
    unsigned reads = 0, writes = 0;

    AdapterBus() { std::strcpy(adapter.owner, dbus_bus_get_unique_name(bus)); }
    ~AdapterBus() { closeBus(replacement); closeBus(caller); }

    DBusMessage *inventory(DBusMessage *m) {
        CHECK(dbus_message_has_path(m, "/") && dbus_message_has_destination(m, bluez));
        if (fault == Fault::ReadDenied)
            return dbus_message_new_error(m, DBUS_ERROR_ACCESS_DENIED, "mock enumeration denied");
        auto *reply = dbus_message_new_method_return(m);
        CHECK(reply);
        if (fault == Fault::BadReply) return reply;
        DBusMessageIter args, array;
        dbus_message_iter_init_append(reply, &args);
        CHECK(dbus_message_iter_open_container(&args, DBUS_TYPE_ARRAY, "{oa{sa{sv}}}", &array));
        CHECK(dbus_message_iter_close_container(&args, &array));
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
                            CHECK(query || dbus_message_has_path(m, adapter.path));
                            auto *reply = query ? inventory(m) :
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
    b.policy(false, 0, Fault::ReplaceOwner);
    b.live(0); // The replacement returns the same address but has a different bus name.
    std::puts("PASS BlueZ controller identity and service allowlist preservation");
}
