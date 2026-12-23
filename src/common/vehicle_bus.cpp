#include "vehicle_bus.h"
#include "input_privacy.h"
#include <dbus/dbus.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <string>
#include <thread>

namespace allplay {
namespace {
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;
constexpr char path[] = "/org/allplay/Inputs1";
constexpr char interface[] = "org.allplay.Inputs1";
constexpr char qtName[] = "org.allplay.Inputs1.View";
constexpr char rxName[] = "org.allplay.Inputs1.Receiver";
constexpr size_t capacity = 64;
struct Packet {
    std::array<uint8_t, 512> bytes{};
    int length = 0;
};

struct CloseBus {
    void operator()(DBusConnection *c) const {
        dbus_connection_close(c);
        dbus_connection_unref(c);
    }
};
using Connection = std::unique_ptr<DBusConnection,CloseBus>;
using Message = std::unique_ptr<DBusMessage,decltype(&dbus_message_unref)>;

bool readLine(const char *path, char *buf, size_t size, uid_t owner) {
    int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return false;
    struct stat st{};
    ssize_t n = -1;
    if (!fstat(fd,&st) && S_ISREG(st.st_mode) && st.st_uid == owner &&
        !(st.st_mode & 0022) && st.st_size > 0 && uint64_t(st.st_size) < size)
        n = read(fd,buf,size);
    close(fd);
    if (n <= 0 || n != st.st_size || size_t(n) >= size || std::memchr(buf,0,n)) return false;
    if (buf[n-1] == '\n') --n;
    buf[n] = 0;
    return n > 0 && !std::strchr(buf,'\n');
}

pid_t expectedPeer(bool gui) {
    const char *file = "/usr/tesla/UI/apps/AllPlayView/inputs.peers";
    uid_t owner = 0;
#ifdef ALLPLAY_INPUTS_TEST
    file = std::getenv("ALLPLAY_TEST_PEERS");
    if (!file) return getpid(); // two independent connections in one test process
    owner = geteuid();
#endif
    char record[96]{}, extra;
    long long stamp;
    int view, rx;
    if (!readLine(file,record,sizeof record,owner) ||
        std::sscanf(record,"v1 %d %d %lld%c",&view,&rx,&stamp,&extra) != 3 ||
        view <= 0 || rx <= 0 || (gui ? view : rx) != getpid()) return 0;
    const auto now = std::chrono::duration_cast<std::chrono::milliseconds>(
        Clock::now().time_since_epoch()).count();
    return stamp > 0 && stamp <= now && now-stamp < 4000 ? (gui ? rx : view) : 0;
}

std::string busAddress(bool gui) {
    const char *addr = std::getenv("DBUS_SESSION_BUS_ADDRESS");
    char line[512]{};
#ifndef ALLPLAY_INPUTS_TEST
    // QtCar gets this from RunQtCar. The receiver has a minimal environment.
    constexpr char sessionFile[] = "/run/service/tesla/.dbus/session-bus/address";
    if (readLine(sessionFile,line,sizeof line,0)) addr = line;
    else if (!gui) return {};
#else
    (void)gui;
    (void)line;
#endif
    // No autolaunch, TCP, alternative buses or system-bus fallback.
    if (!addr || std::strncmp(addr,"unix:",5) || std::strchr(addr,';')) return {};
    return addr;
}

bool query(DBusConnection *c, const char *method, const char *name, int type, void *out) {
    Message msg(dbus_message_new_method_call(DBUS_SERVICE_DBUS,DBUS_PATH_DBUS,
                                             DBUS_INTERFACE_DBUS,method),dbus_message_unref);
    if (!msg || !dbus_message_append_args(msg.get(),DBUS_TYPE_STRING,&name,DBUS_TYPE_INVALID))
        return false;
    Message reply(dbus_connection_send_with_reply_and_block(c,msg.get(),200,nullptr),dbus_message_unref);
    if (!reply) return false;
    if (type == DBUS_TYPE_STRING) {
        const char *result = nullptr;
        if (!dbus_message_get_args(reply.get(),nullptr,type,&result,DBUS_TYPE_INVALID) ||
            !result || result[0] != ':') return false;
        *static_cast<std::string *>(out) = result;
        return true;
    }
    return dbus_message_get_args(reply.get(),nullptr,type,static_cast<dbus_uint32_t *>(out),
                                 DBUS_TYPE_INVALID);
}

std::string identify(DBusConnection *c, const char *wellKnown, pid_t peer) {
    std::string name;
    dbus_uint32_t pid = 0, uid = 0;
    if (!query(c,"GetNameOwner",wellKnown,DBUS_TYPE_STRING,&name) ||
        !query(c,"GetConnectionUnixProcessID",name.c_str(),DBUS_TYPE_UINT32,&pid) ||
        !query(c,"GetConnectionUnixUser",name.c_str(),DBUS_TYPE_UINT32,&uid) ||
        uid != geteuid() || pid != dbus_uint32_t(peer)) return {};
    return name;
}

bool transmit(DBusConnection *c, const char *destination, bool gui, const Packet &p) {
    Message m(dbus_message_new_method_call(destination,path,interface,gui?"Update":"Request"),
              dbus_message_unref);
    if (!m || dbus_connection_get_outgoing_size(c) > 32768) return false;
    // Only unique, verified destinations. No broadcast/match rules.
    dbus_message_set_no_reply(m.get(),true);
    dbus_message_set_auto_start(m.get(),false);
    const uint8_t *bytes = p.bytes.data();
    return dbus_message_append_args(m.get(),DBUS_TYPE_ARRAY,DBUS_TYPE_BYTE,&bytes,p.length,
                                    DBUS_TYPE_INVALID) &&
           dbus_connection_send(c,m.get(),nullptr);
}
} // namespace

struct VehicleBus::Impl {
    const bool gui;
    std::mutex mutex;
    std::condition_variable wake;
    std::atomic<bool> stop{false};
    std::deque<Packet> inbound, outbound;
    uint64_t serial = 0, active = 0;
    std::string lastStatus;
    InputPrivacy protection;
    std::thread worker;
    explicit Impl(bool role) : gui(role), worker([this]{ run(); }) {}
    ~Impl() {
        stop = true;
        wake.notify_one();
        worker.join();
    }

    void status(const char *s) {
        if (lastStatus == s) return;
        lastStatus = s;
        std::fprintf(stderr,"AllPlay inputs %s: %s\n",gui?"view":"receiver",s);
    }
    void pause(int ms) {
        std::unique_lock<std::mutex> lock(mutex);
        wake.wait_for(lock,std::chrono::milliseconds(ms),[&]{return stop || !outbound.empty();});
    }
    void offline() {
        std::lock_guard<std::mutex> lock(mutex);
        active = 0;
        inbound.clear();
        outbound.clear();
    }

    bool exchange(DBusConnection *c, const std::string &peer) {
        std::deque<Packet> sending;
        {
            std::lock_guard<std::mutex> guard(mutex);
            sending.swap(outbound);
        }
        for (const auto &packet : sending) {
            Packet wire;
            if (!protection.encode(gui,packet,wire) || !transmit(c,peer.c_str(),gui,wire))
                return false;
        }
        if (!dbus_connection_read_write(c,0)) return false;
        for (unsigned i=0; i<64; ++i) {
            Message m(dbus_connection_pop_message(c),dbus_message_unref);
            if (!m) break;
            if (dbus_message_has_sender(m.get(),DBUS_SERVICE_DBUS) &&
                dbus_message_is_error(m.get(),DBUS_ERROR_ACCESS_DENIED)) {
                status("session bus denied input message");
                return false;
            }
            if (!dbus_message_is_method_call(m.get(),interface,gui?"Request":"Update") ||
                !dbus_message_has_path(m.get(),path) ||
                !dbus_message_has_sender(m.get(),peer.c_str()) ||
                !dbus_message_has_destination(m.get(),dbus_bus_get_unique_name(c)) ||
                !dbus_message_has_signature(m.get(),"ay") ||
                dbus_message_contains_unix_fds(m.get())) continue;
            const uint8_t *bytes = nullptr;
            Packet p, wire;
            if (!dbus_message_get_args(m.get(),nullptr,DBUS_TYPE_ARRAY,DBUS_TYPE_BYTE,
                                       &bytes,&wire.length,DBUS_TYPE_INVALID) ||
                wire.length <= 0 || size_t(wire.length)>wire.bytes.size()) return false;
            std::memcpy(wire.bytes.data(),bytes,wire.length);
            if (!protection.decode(gui,wire,p)) return false;
            std::lock_guard<std::mutex> guard(mutex);
            if (inbound.size() >= capacity) return false;
            inbound.push_back(p);
        }
        return true;
    }

    void run() {
        if (!dbus_threads_init_default()) {
            status("D-Bus unavailable, inputs disabled");
            return;
        }
        while (!stop) {
            const auto expected = expectedPeer(gui);
            if (!expected) { status("waiting for rootd peer registration"); pause(400); continue; }
            const auto address = busAddress(gui);
            if (address.empty()) { status("session bus address unavailable"); pause(1000); continue; }
            DBusError error = DBUS_ERROR_INIT;
            Connection c(dbus_connection_open_private(address.c_str(), &error));
            bool denied = dbus_error_has_name(&error, DBUS_ERROR_ACCESS_DENIED);
            dbus_error_free(&error);
            if (!c) {
                status(denied ? "session bus connection denied" : "session bus unavailable");
                // A denied socket cannot be used to send a separate error
                // report. Keep the error local and avoid an audit storm.
                pause(denied ? 5000 : 1000);
                continue;
            }
            dbus_connection_set_exit_on_disconnect(c.get(),false);
            dbus_connection_set_max_message_size(c.get(),65536);
            dbus_connection_set_max_received_size(c.get(),131072);
            if (!dbus_bus_register(c.get(),nullptr) ||
                dbus_bus_request_name(c.get(),gui?qtName:rxName,DBUS_NAME_FLAG_DO_NOT_QUEUE,
                                      nullptr) != DBUS_REQUEST_NAME_REPLY_PRIMARY_OWNER) {
                status("session bus registration failed"); pause(1000); continue;
            }
            std::string peer;
            auto next = Clock::time_point{};
            while (!stop && dbus_connection_get_is_connected(c.get())) {
                if (Clock::now() >= next) {
                    if (expectedPeer(gui) != expected) { status("peer registration changed"); break; }
                    auto verified = identify(c.get(),gui?rxName:qtName,expected);
                    if (verified != peer) {
                        offline();
                        peer = std::move(verified);
                        if (!peer.empty()) {
                            if (!protection.begin(gui)) { status("input privacy unavailable"); return; }
                            std::lock_guard<std::mutex> lock(mutex);
                            active = ++serial;
                        }
                    }
                    status(peer.empty()?"waiting for verified D-Bus peer":"D-Bus peer verified");
                    next = Clock::now() + (peer.empty()?150ms:500ms);
                }
                if (!peer.empty() && !exchange(c.get(),peer)) break;
                pause(peer.empty()?75:10);
            }
            offline();
            c.reset();
            if (!stop) pause(250);
        }
        offline();
    }
};

VehicleBus::VehicleBus(bool gui) : impl(new Impl(gui)) {}
VehicleBus::~VehicleBus() = default;
uint64_t VehicleBus::epoch() const {
    std::lock_guard<std::mutex> lock(impl->mutex);
    return impl->active;
}

bool VehicleBus::send(uint64_t epoch, const void *data, size_t size) {
    Packet p;
    if (!epoch || !size || size > p.bytes.size()) return false;
    std::memcpy(p.bytes.data(),data,size);
    p.length = int(size);
    std::lock_guard<std::mutex> lock(impl->mutex);
    if (epoch != impl->active || impl->outbound.size() >= capacity) return false;
    impl->outbound.push_back(p);
    impl->wake.notify_one();
    return true;
}

int VehicleBus::read(uint64_t epoch, void *data, size_t size) {
    std::lock_guard<std::mutex> lock(impl->mutex);
    if (!epoch || epoch != impl->active) return -1;
    auto &queue = impl->inbound;
    if (queue.empty()) return 0;
    auto &p = queue.front();
    bool valid = size == size_t(p.length);
    if (valid) std::memcpy(data,p.bytes.data(),size);
    queue.pop_front();
    return valid ? 1 : -1;
}
} // namespace allplay
