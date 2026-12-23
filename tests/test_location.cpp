#include "location.h"
#include "location_link.h"

#include <cstdio>
#include <cstdlib>

#define CHECK(test) do { if (!(test)) { \
    std::fprintf(stderr, "location test failed on line %d: %s\n", __LINE__, #test); \
    std::abort(); \
} } while (false)

namespace {
using allplay::LocationFix;
using Status = allplay::StatusReporter;
using Reporter = allplay::LocationReporter;
using core::iap2::Params;
using namespace std::chrono_literals;

LocationFix example()
{
    LocationFix f;
    f.valid = true;
    f.utcMs = 1711197319123ULL; // 2024-03-23 12:35:19.123 UTC
    f.latitude = 48 + 7.038 / 60;
    f.longitude = 11 + 31.0 / 60;
    f.altitudeM = 545.4;
    f.speedMps = 22.4 * 1852 / 3600;
    f.courseDeg = 84.4;
    f.hdop = 0.9;
    f.satellites = 8;
    return f;
}

void sentences()
{
    Reporter r;
    auto sample = example();
    int reads = 0;
    const auto read = [&](LocationFix& f) { ++reads; f = sample; return true; };
    CHECK(r.poll(read, 0, sample.utcMs).empty() && reads == 0);
    r.request(Reporter::start, Params().voidv(1).voidv(2).u32(0x8001, 2000).encode());
    const auto lines = r.poll(read, 0, sample.utcMs);
    CHECK(lines.size() == 2 && reads == 1);
    CHECK(lines[0] == "$GPGGA,123519.123,4807.03800,N,01131.00000,E,1,08,0.9,545.4,M,,M,,*4C\r\n");
    CHECK(lines[1] == "$GPRMC,123519.123,A,4807.03800,N,01131.00000,E,22.40,84.4,230324,,,A*59\r\n");
    CHECK(r.poll(read, 999, sample.utcMs).empty() && reads == 1);
    CHECK(r.poll(read, 1000, sample.utcMs).empty()); // never republish a cached fix
    sample.utcMs += 1000;
    sample.latitude = -0.000000001;
    sample.longitude = -179.999999999;
    sample.speedMps = sample.courseDeg = LocationFix::missing;
    const auto next = r.poll(read, 1000, sample.utcMs);
    CHECK(next.size() == 1);
    CHECK(next[0] == "$GPRMC,123520.123,A,0000.00000,S,18000.00000,W,,,230324,,,A*6B\r\n");
    sample.utcMs += 1000;
    CHECK(r.poll(read, 2000, sample.utcMs).size() == 2);
    r.request(Reporter::stop, {});
    const int before = reads;
    CHECK(r.poll(read, 5000, sample.utcMs).empty() && reads == before);
}

void validation()
{
    Reporter r;
    auto sample = example();
    const auto utc = sample.utcMs;
    bool available = false;
    const auto read = [&](LocationFix& f) { f = sample; return available; };
    r.request(Reporter::start, Params().voidv(1).encode());
    CHECK(r.poll(read, 0, utc).empty());
    CHECK(r.health().polls == 1 && r.health().misses == 1 && !r.health().valid);
    available = true;
    CHECK(r.poll(read, 0, utc + 3001).empty());
    CHECK(r.poll(read, 0, utc - 1001).empty());
    sample.valid = false;
    CHECK(r.poll(read, 0, utc).empty());
    sample = example();
    sample.latitude = LocationFix::missing;
    CHECK(r.poll(read, 0, utc).empty());
    sample = example();
    sample.longitude = 180.1;
    CHECK(r.poll(read, 0, utc).empty());
    sample.latitude = sample.longitude = 0;
    CHECK(r.poll(read, 0, utc).empty());
    sample = example();
    CHECK(r.poll(read, 0, utc).size() == 1);
    CHECK(r.health().valid == (1u << 1));
    sample.utcMs += 1000;
    for (const auto& body : {Params().voidv(3).encode(), Params().u32(0x8002, 1000).encode(),
                             Params().encode(), Params().u16(0, 0).voidv(5).encode(),
                             Params().u16(0, 7).voidv(1).encode(), Params().u8(0, 0).voidv(2).encode(),
                             Params().u16(0, 0).u16(0, 0).voidv(1).encode(),
                             Params().u8(1, 1).encode(), Params().voidv(1).u8(0x8001, 0).encode(),
                             std::vector<uint8_t>{0,4,0,1,0,5,0,2}}) {
        r.request(Reporter::start, body);
        CHECK(!r.subscribed() && r.poll(read, 1000, sample.utcMs).empty() && !r.health().polls);
    }
    r.request(Reporter::start, Params().u32(0, 2500).voidv(2).encode());
    CHECK(r.poll(read, 0, sample.utcMs).size() == 1 && r.health().valid == (1u << 2));
    sample.utcMs += 2500;
    CHECK(r.poll(read, 2499, sample.utcMs).empty());
    CHECK(r.poll(read, 2500, sample.utcMs).size() == 1);
}

void vehicleStatus()
{
    using Values = Status::Values;
    Status status;
    unsigned reads = 0;
    uint32_t fields = 0;
    bool available = false;
    allplay::VehicleStatus sample{250.4, -3.6, 22.5};
    const auto read = [&](allplay::VehicleStatus& result) {
        ++reads;
        fields = result.requested;
        result = sample;
        return available;
    };
    CHECK(status.poll(read, 0).empty() && reads == 0);
    status.request(Status::start, Params().voidv(4).voidv(6).encode());
    CHECK(status.poll(read, 0).empty() && reads == 1 && fields == ((1u << 4) | (1u << 6)));
    available = true;
    CHECK(status.poll(read, 999).empty() && reads == 1);
    CHECK(status.poll(read, 1000) == Values({{4, 0xfffc}}));
    sample.outsideC = -4.2;
    CHECK(status.poll(read, 2000).empty()); // same rounded temperature
    status.request(Status::stop, {});
    CHECK(status.poll(read, 3000).empty() && reads == 3);
    status.request(Status::start, Params().voidv(11).encode());
    CHECK(status.poll(read, 4000) == Values({{11, 250}}) && fields == (1u << 11));
    status.request(Status::start, Params().voidv(3).voidv(4).voidv(5).voidv(11).encode());
    CHECK(status.poll(read, 5000) == Values({{3, 250}, {4, 0xfffc}, {5, 23}, {11, 250}}));
    sample.rangeKm = 0;
    sample.outsideC = LocationFix::missing;
    CHECK(status.poll(read, 6000) == Values({{3, 0}, {11, 0}}));
    sample = {-1, 32768, -32769};
    CHECK(status.poll(read, 7000).empty());
    const auto before = reads;
    for (const auto& request : {Params().encode(), Params().voidv(17).encode(), Params().u8(4, 1).encode(),
                                std::vector<uint8_t>{0,4,0,3,0,6,0,5}}) {
        status.request(Status::start, request);
        CHECK(status.poll(read, 8000).empty() && reads == before);
    }
    sample = {150, 9, -10};
    status.request(Status::start, Params().voidv(3).voidv(11).voidv(21).encode());
    CHECK(status.poll(read, 9000) == Values({{3, 150}, {11, 150}}));
    CHECK(status.health().valid == ((1u << 3) | (1u << 11)));
    CHECK(status.poll(read, 38000).empty());
    CHECK(status.poll(read, 39000) == Values({{3, 150}, {11, 150}}));
    sample.rangeKm = LocationFix::missing;
    CHECK(status.poll(read, 69000).empty() && !status.health().valid);
}

void connection()
{
    std::atomic<uint64_t> generation{0};
    std::atomic<int> reads{0}, writes{0};
    core::iap2::WirelessTriggerConfig cfg;
    cfg.locationFix = [&](LocationFix& f) { ++reads; f = example(); return true; };
    const auto send = [&](const std::vector<uint8_t>& data, uint64_t id) {
        CHECK(id == 7 && data.size() >= 6 && data[0] == 0xff);
        ++writes;
        return true;
    };
    {
        allplay::LocationLink link(cfg, [&] { return generation.load(); }, send);
        std::this_thread::sleep_for(100ms);
        CHECK(writes == 0);
        generation = 7;
        for (int i = 0; i < 100 && !writes; ++i) std::this_thread::sleep_for(10ms);
        CHECK(writes == 1);
        generation = 8;
        std::this_thread::sleep_for(150ms);
        link.feed({0xff, 0x55, 0x02, 0x00, 0xee, 0x10});
    }
    CHECK(writes == 1 && reads == 0);
}

enum class Handshake { IdentifyFirst, AuthenticateFirst, RejectGuidance, Tunnel };

// Exercise the actual link and CSM framing in memory, without a socket,
// credentials or any physical phone.
void subscription(Handshake handshake)
{
    using namespace core::iap2;
    using namespace std::chrono;
    using Bytes = std::vector<uint8_t>;
    std::deque<Bytes> packets;
    std::mutex mutex;
    std::condition_variable changed;
    std::atomic<int> reads{0}, statusReads{0};
    const bool tunnel = handshake == Handshake::Tunnel;
    WirelessTriggerConfig cfg;
    cfg.projectionTunnel = tunnel;
    cfg.locationFix = [&](LocationFix& f) {
        f = example();
        f.utcMs = duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
        ++reads;
        return true;
    };
    cfg.vehicleStatus = [&](allplay::VehicleStatus& status) {
        CHECK(status.requested == (tunnel ? (1u << 3) | (1u << 11) : (1u << 4)));
        ++statusReads;
        status.rangeKm = 150;
        status.outsideC = -9;
        status.insideC = 21;
        return true;
    };
    allplay::LocationLink link(cfg, [] { return 5; }, [&](const Bytes& data, uint64_t id) {
        CHECK(id == 5);
        std::lock_guard<std::mutex> lk(mutex);
        packets.push_back(data);
        changed.notify_one();
        return true;
    }, true);
    {
        std::unique_lock<std::mutex> lk(mutex);
        CHECK(!changed.wait_for(lk, 100ms, [&] { return !packets.empty(); }));
    }

    LinkConfig config = tunnel ? LinkConfig::forProjectionTunnel() : LinkConfig{};
    config.initiator = false;
    if (!tunnel) config.maxAcknowledgements = 1;
    LinkEngine phone(config);
    CsmFramer framer;
    phone.start(0);
    auto flush = [&] {
        Bytes out;
        if (phone.takeOutput(&out)) link.feed(out);
    };
    auto send = [&](uint16_t id, const Params& params = {}) {
        CHECK(phone.sendControl(csmFrame(id, params.encode()), 0));
        flush();
    };
    auto receive = [&] {
        std::unique_lock<std::mutex> lk(mutex);
        CHECK(changed.wait_for(lk, 5s, [&] { return !packets.empty(); }));
        const auto data = std::move(packets.front());
        packets.pop_front();
        lk.unlock();
        phone.feed(data.data(), data.size(), 0);
        CHECK(!phone.dead());
        flush();
    };
    auto message = [&](uint16_t expected) {
        uint16_t id;
        Bytes body, data;
        while (!framer.next(&id, &body)) {
            if (!phone.nextControl(&data)) { receive(); continue; }
            framer.feed(data.data(), data.size());
        }
        CHECK(id == expected);
        std::vector<Param> params;
        CHECK(parseParams(body.data(), body.size(), &params));
        return params;
    };
    auto identification = [&](bool guidance) {
        const auto identity = message(0x1d01);
        CHECK(findParam(identity, 20) && findParam(identity, 22) && findParam(identity, 24));
        const auto* vehicle = findParam(identity, 20);
        std::vector<Param> capabilities;
        CHECK(parseParams(vehicle->payload.data(), vehicle->payload.size(), &capabilities));
        CHECK(findParam(capabilities, 0) && paramU16(*findParam(capabilities, 0)) == 3);
        const auto* gps = findParam(identity, 22);
        CHECK(parseParams(gps->payload.data(), gps->payload.size(), &capabilities));
        CHECK(findParam(capabilities, 0) && findParam(capabilities, 0)->payload == Bytes({0, 0}));
        CHECK(findParam(capabilities, 17) && findParam(capabilities, 18));
        CHECK(!findParam(capabilities, 19) && !findParam(capabilities, 20));
        const auto* status = findParam(identity, 21);
        CHECK(status && parseParams(status->payload.data(), status->payload.size(), &capabilities));
        CHECK(capabilities.size() == 6);
        CHECK(findParam(capabilities, 0) && paramU16(*findParam(capabilities, 0)) == 4);
        // The fixture provides only v19 sources, without the extended EV services.
        for (uint16_t field : {3,4,5,11}) CHECK(findParam(capabilities, field));
        const auto* sent = findParam(identity, 6);
        const auto* received = findParam(identity, 7);
        const auto* route = findParam(identity, 30);
        CHECK(sent && received);
        if (guidance) {
            Bytes tx, rx;
            if (tunnel) {
                tx = {0xaa, 1, 0xaa, 3};
                rx = {0xaa, 0, 0xaa, 2, 0xaa, 4, 0xaa, 5};
            }
            tx.insert(tx.end(), {0x52, 0, 0x52, 3, 0xa1, 1, 0xff, 0xfb});
            rx.insert(rx.end(), {0x52, 1, 0x52, 2, 0x52, 4, 0xa1, 0, 0xa1, 2, 0xff, 0xfa, 0xff, 0xfc});
            CHECK(sent->payload == tx && received->payload == rx);
            CHECK(route && parseParams(route->payload.data(), route->payload.size(), &capabilities));
            const auto* component = findParam(capabilities, 0);
            CHECK(component && paramU16(*component) == 42);
            const auto* capacity = findParam(capabilities, 6);
            CHECK(capacity && paramU16(*capacity) == 512);
        } else {
            CHECK(!route);
            CHECK(sent->payload == Bytes({0xa1, 1, 0xff, 0xfb}));
            CHECK(received->payload == Bytes({0xa1, 0, 0xa1, 2, 0xff, 0xfa, 0xff, 0xfc}));
        }
    };
    if (tunnel) link.tunnelConnected(); // The head unit must initiate this link.
    else flush();
    while (!phone.ready()) receive();
    if (handshake == Handshake::AuthenticateFirst) send(0xaa05);
    send(0x1d00); // StartIdentification
    identification(true);
    if (handshake == Handshake::RejectGuidance) {
        send(0x1d03, Params().voidv(30));
        identification(false);
    }
    send(0x1d02); // IdentificationAccepted
    if (handshake != Handshake::AuthenticateFirst) {
        // The test-only empty certificate reply must arrive before any subscription.
        send(0xaa00);
        message(0xaa01);
        send(0xaa05);
    }
    if (handshake != Handshake::RejectGuidance) {
        const auto start = message(0x5200);
        CHECK(start.size() == 4 && start[0].id == 0 && paramU16(start[0]) == 42);
        for (size_t i = 1; i < start.size(); ++i)
            CHECK(start[i].id == i && start[i].payload.empty());
        send(0x5201, Params().u16(0, 42).u8(1, 1).u16List(13, {0}).u16(14, 1)
                              .str(19, "高德地图").u8(20, 1));
        send(0x5202, Params().u16(0, 42).u16(1, 0).str(2, "mock").u8(3, 1)
                              .str(4, "mock").u32(5, 100));
    }
    // Duplicate successes cannot trigger a second subscription. The next control
    // message must be the GPS report, even after a rejected route capability.
    send(0x1d02);
    send(0xaa05);
    CHECK(!reads && !statusReads);
    // This is the StartLocationInformation body captured in DiPlay's in-car test.
    // PASCD (4) is not advertised or returned by this implementation.
    if (tunnel) send(Reporter::start, Params().u16(0, 0).voidv(1).voidv(2).voidv(4).u32(0x8001, 1000));
    else send(Reporter::start, Params().voidv(1).voidv(2));
    const auto report = message(Reporter::update);
    CHECK(reads == 1 && report.size() == 1 && report[0].id == 0);
    const auto nmea = paramString(report[0]);
    CHECK(nmea.find("$GPGGA,") == 0 && nmea.find("\r\n$GPRMC,") != std::string::npos);
    CHECK(nmea.find("$PASCD") == std::string::npos && nmea.find('\0') == std::string::npos);
    CHECK(nmea.substr(nmea.size() - 2) == "\r\n");
    CHECK(statusReads == 0);
    send(Reporter::stop);
    if (tunnel) send(Status::start, Params().voidv(3).voidv(11).voidv(21));
    else send(Status::start, Params().voidv(4));
    const auto changes = message(Status::update);
    if (tunnel) {
        CHECK(changes.size() == 2 && changes[0].id == 3 && changes[1].id == 11);
        CHECK(paramU16(changes[0]) == 150 && paramU16(changes[1]) == 150);
    } else {
        CHECK(changes.size() == 1 && changes[0].id == 4 && paramU16(changes[0]) == 0xfff7);
    }
    send(Status::stop);
    if (handshake == Handshake::IdentifyFirst || tunnel) std::this_thread::sleep_for(1100ms);
    CHECK(reads == 1 && statusReads == 1);
}

} // namespace

int main()
{
    sentences();
    validation();
    vehicleStatus();
    connection();
    subscription(Handshake::IdentifyFirst);
    subscription(Handshake::AuthenticateFirst);
    subscription(Handshake::RejectGuidance);
    subscription(Handshake::Tunnel);
    std::puts("Location tests passed");
}
