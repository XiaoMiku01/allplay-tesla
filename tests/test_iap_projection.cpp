#include "iap_projection.h"
#include "posix/posix.h"

#include <arpa/inet.h>
#include <cassert>
#include <chrono>
#include <sys/socket.h>
#include <unistd.h>

namespace allplay::posix {
std::unique_ptr<core::IMdnsAdvertiser> makeMdnsAdvertiser() { return {}; }
}

int main()
{
    using namespace core::bplist;
    using namespace std::chrono_literals;
    using Bytes = std::vector<uint8_t>;
    const auto services = allplay::posix::makePlatformServices();
    const Bytes shared(32, 42);
    const core::UdpPeer peer{{0,0,0,0,0,0,0,0,0,0,0xff,0xff,127,0,0,1}, 0, true};
    std::atomic<uint64_t> generation{0};
    std::atomic<unsigned> writes{0};
    core::iap2::WirelessTriggerConfig config;
    config.locationFix = [](auto&) { assert(false && "no data before subscription"); return false; };
    config.vehicleStatus = [](auto&) { assert(false && "no data before subscription"); return false; };
    allplay::IapProjection projection(config, [&] { return generation.load(); },
        [&](const Bytes& data, uint64_t gen) {
            assert(gen == 11 && data.size() >= 6 && data[0] == 0xff);
            if (writes == 0) assert(data[1] == 0x55);
            if (writes == 1) assert(data[1] == 0x5a);
            ++writes;
            return true;
        }, false);
    auto read = [](const Ptr& value) {
        const auto bytes = serialize(value);
        return parse(bytes.data(), bytes.size());
    };
    const auto uuid = str("e9459fd0-bcad-4c45-820f-1e72447ef2f2");
    auto request = [&](Ptr client, Ptr seed, Ptr scid) {
        std::vector<std::pair<std::string, Ptr>> v{{"type",u(130)}, {"clientTypeUUID",client}};
        if (seed) v.emplace_back("seed", seed);
        if (scid) v.emplace_back("streamConnectionID", scid);
        return read(dict(v));
    };
    const auto stream = request(uuid, u(UINT64_MAX), u(123));
    auto setup = [&](const NodePtr& s) { return projection.setup(s, &services, shared, peer); };
    assert(!setup(request(str("other"),u(1),{})));
    assert(!setup(request(uuid, {}, {})));
    assert(!setup(request(uuid, str("1"), {})));
    assert(!projection.setup(stream, &services, shared, {}));
    assert(!projection.setup(stream, &services, {}, peer));
    assert(!projection.setup(stream, nullptr, shared, peer));
    const auto reply = read(setup(stream));
    assert(uintOf(dictGet(reply,"type")) == 130 && uintOf(dictGet(reply,"streamID")) == 1);
    assert(uintOf(dictGet(reply,"streamConnectionID")) == 123);
    const auto port = uintOf(dictGet(reply,"dataPort"));
    assert(port && port <= 65535);
    projection.teardown(request(uuid, u(32), u(123)));
    projection.teardown(request(uuid, u(UINT64_MAX), u(99)));
    assert(uintOf(dictGet(read(setup(stream)), "dataPort")) == port);
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    assert(fd >= 0 && connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof addr) == 0);
    std::this_thread::sleep_for(100ms);
    assert(!writes);
    generation = 11;
    for (int i = 0; i < 150 && writes < 2; ++i) std::this_thread::sleep_for(10ms);
    assert(writes >= 2);
    projection.teardown(stream);
    close(fd);
    const auto next = request(uuid, u(0), {});
    assert(!dictGet(read(setup(next)), "streamConnectionID"));
    const auto before = writes.load();
    projection.feed({0xff,0x55,2,0,238,16});
    std::this_thread::sleep_for(100ms);
    assert(before == writes);
    projection.teardown(next);
    projection.teardown(next);
    return 0;
}
