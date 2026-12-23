// No real QtCar model, phone, or location service is used.
#include "vehicle_sample.h"
#include "vehicle_bus.h"
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <string>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <thread>
#include <unistd.h>

#define CHECK(t) do { if (!(t)) { std::fprintf(stderr, "failed line %d: %s\n", __LINE__, #t); std::exit(1); } } while (0)

namespace {
using namespace allplay;
using namespace std::chrono_literals;

// Private UNIX sockets only. Distinguish missing service from an actual
// permission error using the same libdbus transport as the QtCar view.
void connectionErrors() {
    const char *session = std::getenv("DBUS_SESSION_BUS_ADDRESS");
    CHECK(session);
    std::string original(session);
    char dir[] = "/tmp/inputs-bus.XXXXXX";
    CHECK(mkdtemp(dir));
    sockaddr_un server{};
    server.sun_family = AF_UNIX;
    std::snprintf(server.sun_path, sizeof server.sun_path, "%s/bus", dir);
    int bus = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    CHECK(bus >= 0);
    CHECK(!setenv("DBUS_SESSION_BUS_ADDRESS", (std::string("unix:path=") + server.sun_path).c_str(), 1));
    {
        VehicleBus absent(true);
        std::this_thread::sleep_for(150ms);
        CHECK(!absent.epoch());
    }
    CHECK(!bind(bus, reinterpret_cast<sockaddr *>(&server), sizeof server));
    CHECK(!chmod(server.sun_path, 0000));
    if (access(server.sun_path, W_OK) != 0) {
        VehicleBus blocked(true);
        std::this_thread::sleep_for(150ms);
        CHECK(!blocked.epoch());
    }
    CHECK(!setenv("DBUS_SESSION_BUS_ADDRESS", original.c_str(), 1));
    close(bus);
    CHECK(!unlink(server.sun_path) && !rmdir(dir));
}

struct Model {
    std::map<std::string, double> values;
    bool rollover = false;
    int reads = 0;
    bool dropFix = false;
    int flag(const char *key, const char **issue = nullptr) {
        if (issue) *issue = values.count(key) ? nullptr : "not_found";
        if (dropFix && std::string(key) == "LOC_geoValidFix") {
            dropFix = false;
            values[key] = 0;
            return 1;
        }
        return values.count(key) ? int(values.at(key)) : -1;
    }
    double number(const char *key, const char **issue = nullptr) {
        ++reads;
        if (issue) *issue = values.count(key) ? nullptr : "not_found";
        if (!values.count(key)) return LocationFix::missing;
        double result = values.at(key);
        if (rollover && std::string(key) == "LOC_geoTimestamp") ++values[key];
        return result;
    }
};

constexpr uint64_t utc = 1735689600500ULL;
void diagnostics() {
    Model m;
    auto &v = m.values;
    GpsSampleInfo d;
    const auto stage = [&] { return std::string(d.stage); };
    auto sample = [&](uint64_t now = utc) { return sampleVehicle(m, true, now, 0, &d).fix; };
    CHECK(!sampleVehicle(m, false, utc, 0, &d).fix.valid && !m.reads && stage() == "off");
    v["LOC_geoLat"] = 10;
    v["LOC_geoLon"] = 20;
    CHECK(!sample().valid && stage() == "valid_fix" && d.map.valid && !d.raw.valid);
    CHECK(std::string(d.fix) == "not_found" && std::string(d.raw.lat) == "not_found");
    v["LOC_geoValidFix"] = 1;
    CHECK(!sample().valid && stage() == "timestamp" && !d.hasAge && d.map.valid);
    v["LOC_geoTimestamp"] = utc / 1000;
    CHECK(sample().valid && stage() == "ready" && d.ageMs == 500 && !d.raw.valid);
    v["LOC_geoHwRawLat"] = 0;
    v["LOC_geoHwRawLon"] = 0;
    CHECK(sample().valid && !d.raw.valid && d.map.valid && std::string(d.raw.lon) == "zero");
    v["LOC_geoHwRawLat"] = 91;
    v["LOC_geoHwRawLon"] = LocationFix::missing;
    CHECK(sample().valid && std::string(d.raw.lat) == "out_of_range" &&
          std::string(d.raw.lon) == "nonfinite");
    v["LOC_geoHwRawLat"] = 0;
    v["LOC_geoHwRawLon"] = -42;
    auto f = sample();
    CHECK(f.valid && f.latitude == 10 && f.longitude == 20 && stage() == "ready");
    v.erase("LOC_geoLon");
    CHECK(!sample().valid && stage() == "geo_coordinates" && !d.map.valid && d.raw.valid &&
          std::string(d.map.lon) == "not_found");
    v["LOC_geoLat"] = 0;
    v["LOC_geoLon"] = 0;
    CHECK(!sample().valid && stage() == "geo_coordinates" && d.raw.valid);
    v["LOC_geoLon"] = 20;
    CHECK(sample(utc + 2500).valid && sample(utc - 1500).valid);
    CHECK(!sample(utc + 2501).valid && stage() == "stale" && d.raw.valid);
    CHECK(!sample(utc - 1501).valid && stage() == "future" && d.raw.valid);
    m.rollover = true;
    CHECK(!sample().valid && stage() == "timestamp_recheck");
    m.rollover = false;
    v["LOC_geoTimestamp"] = utc / 1000;
    m.dropFix = true;
    CHECK(!sample().valid && stage() == "fix_recheck");
    const int reads = m.reads;
    CHECK(!sampleVehicle(m, false, utc, 0, &d).fix.valid && m.reads == reads && stage() == "off");
}

VehicleState sampling() {
    Model m;
    auto &v = m.values;
    auto sample = [&] { return sampleVehicle(m, true, utc); };
    CHECK(sample().night == -1 && sample().rightHandDrive == -1);
    v["LOC_solarAngleDayMode"] = 0;
    CHECK(sample().night == 1);
    v["VAPI_isNighttime"] = 0;
    CHECK(sample().night == 0);
    v["GUI_dayMode"] = 0;
    v["VAPI_rightHandDrive"] = 1;
    v["LOC_geoValidFix"] = 1;
    m.reads = 0;
    CHECK(!sampleVehicle(m, false, utc).fix.valid && m.reads == 0);
    v["VAPI_ratedRange"] = 100;
    v["HVAC_outsideTemp"] = -11.5;
    v["HVAC_insideTemp"] = 18.5;
    auto outside = sampleVehicle(m, false, utc, outsideField).status;
    CHECK(outside.outsideC == -11.5 && std::isnan(outside.rangeKm) && m.reads == 1);
    CHECK(std::isnan(sampleVehicle(m, false, utc, insideField).status.insideC));
    v["HVAC_insideTempValid"] = 1;
    auto status = sampleVehicle(m, false, utc, statusFields).status;
    CHECK(status.insideC == 18.5 && std::abs(status.rangeKm - 160.9344) < 0.00001);
    v["VAPI_ratedRange"] = -1;
    CHECK(std::isnan(sampleVehicle(m, false, utc, rangeFields).status.rangeKm));
    v["LOC_geoTimestamp"] = utc / 1000;
    v["LOC_geoLat"] = 12.125;
    v["LOC_geoLon"] = -90.125;
    v["LOC_geoSpd"] = 12.0;
    v["LOC_geoHdg"] = 42;
    v["LOC_geoSatellitesInUse"] = 10;
    CHECK(std::isnan(sample().fix.courseDeg));
    v["LOC_geoUsingTrueHeading"] = 1;
    auto a = sample();
    CHECK(a.rightHandDrive == 1 && a.night == 1 && a.fix.valid);
    CHECK(a.fix.utcMs == utc - 500 && a.fix.satellites == 10);
    CHECK(a.fix.courseDeg == 42 && a.fix.speedMps == 12);
    CHECK(std::isnan(a.fix.hdop) && std::isnan(a.fix.altitudeM));
    v["LOC_geoSpd"] = 0.01;
    CHECK(std::isnan(sample().fix.courseDeg));
    v["LOC_geoLon"] += 0.001;
    v["LOC_geoTimestamp"] += 1;
    auto b = sample();
    CHECK(b.fix.valid && b.fix.longitude > a.fix.longitude && b.fix.utcMs == a.fix.utcMs + 1000);
    CHECK(!sampleVehicle(m, true, utc + 4000).fix.valid);
    CHECK(!sampleVehicle(m, true, utc - 2000).fix.valid);
    m.rollover = true;
    CHECK(!sample().fix.valid);
    m.rollover = false;
    v["LOC_geoTimestamp"] = utc / 1000;
    v["LOC_geoLat"] = -91;
    CHECK(!sample().fix.valid);
    v.erase("LOC_geoLat");
    v["LOC_geoHwRawLat"] = 10;
    v["LOC_geoHwRawLon"] = 20;
    CHECK(!sample().fix.valid);
    v["LOC_geoLat"] = 32;
    v["LOC_geoValidFix"] = 0;
    CHECK(!sample().fix.valid);
    a.status = status;
    return a;
}

template<class F> bool waitFor(F predicate) {
    auto deadline = std::chrono::steady_clock::now()+2500ms;
    while (!predicate()) {
        if (std::chrono::steady_clock::now()>deadline) return false;
        std::this_thread::sleep_for(3ms);
    }
    return true;
}

void transport(const VehicleState &state) {
    VehicleLink host;
    CHECK(!host.pollHost() && !host.session());
    VehicleMessage message;
    {
        VehicleLink pump;
        auto read = [&] { return waitFor([&]{ return pump.receive(message); }); };
        auto poll = [&] { return waitFor([&]{ return host.pollHost(); }); };
        CHECK(waitFor([&]{ pump.request(0,true); return host.pollHost(); }));
        CHECK(!host.wantsLocation() && !host.ownsMedia());
        CHECK(host.publish(state) && !host.key(WheelAction::Next, true));
        CHECK(read() && !message.state.fix.valid && message.state.rightHandDrive == 1);
        pump.request(11, false);
        CHECK(poll() && host.session() == 11);
        CHECK(host.publish(state) && read() && !message.state.fix.valid);
        CHECK(!message.state.status.requested && std::isnan(message.state.status.rangeKm));
        pump.request(11, false, true, outsideField);
        CHECK(poll() && host.requestedStatus() == outsideField && !host.wantsLocation());
        CHECK(host.publish(state) && read() && !message.state.fix.valid);
        CHECK(message.state.status.outsideC == -11.5 && std::isnan(message.state.status.insideC));
        CHECK(std::isnan(message.state.status.rangeKm));
        pump.request(11, false, true, outsideField, true);
        CHECK(poll() && host.promptPlaying() && host.requestedStatus() == outsideField);
        pump.request(11, false, true, outsideField, false);
        CHECK(poll() && !host.promptPlaying() && host.ownsMedia());
        pump.request(11, false, true, outsideField, true);
        CHECK(poll() && host.promptPlaying());
        CHECK(host.key(WheelAction::Previous, true));
        pump.request(12, true, true, statusFields);
        CHECK(!pump.receive(message)); // stale press must not follow the phone
        CHECK(poll() && host.wantsLocation() && !host.promptPlaying());
        CHECK(host.publish(state) && read());
        CHECK(message.kind == VehicleMessage::State && message.state.fix.valid);
        CHECK(message.state.fix.longitude == state.fix.longitude && message.state.night == 1);
        CHECK(message.state.status.rangeKm == state.status.rangeKm && message.state.status.insideC == 18.5);
        for (auto action : {WheelAction::Next, WheelAction::Previous, WheelAction::PlayPause, WheelAction::Voice}) {
            CHECK(host.key(action, true) && host.key(action, false));
            CHECK(read() && message.kind == VehicleMessage::Key);
            CHECK(message.action == action && message.down);
            CHECK(read() && message.action == action && !message.down);
            CHECK(!pump.receive(message));
        }
        pump.request(0, true, true, 0, true); // video survives an event socket reconnect
        CHECK(poll() && !host.session() && host.ownsMedia() && !host.wantsLocation() && !host.promptPlaying());
        CHECK(!host.key(WheelAction::Next, true));
        pump.request(0, false);
        CHECK(poll() && !host.session() && !host.ownsMedia());
        pump.request(13, true, true, 0, true);
        CHECK(poll() && host.session() == 13 && host.promptPlaying());
    }
    CHECK(waitFor([&]{ host.pollHost(); return !host.session() && !host.ownsMedia(); }));
    CHECK(!host.promptPlaying());
    VehicleLink stalled;
    CHECK(waitFor([&]{ stalled.request(21,true,true,statusFields,true); return host.pollHost(); }));
    // A request without a reply must not claim controls or collect location.
    CHECK(!host.ownsMedia() && !host.wantsLocation() && !host.requestedStatus() && !host.promptPlaying());
    CHECK(!host.key(WheelAction::Voice,true));
    CHECK(host.publish(state));
    CHECK(waitFor([&]{return stalled.receive(message);}));
    CHECK(waitFor([&]{ stalled.request(21,true,true,0,true); return host.pollHost() && host.session() == 21; }));
    CHECK(host.promptPlaying());
    std::this_thread::sleep_for(800ms);
    CHECK(!host.pollHost() && !host.session() && !host.ownsMedia() && !host.wantsLocation());
    CHECK(!host.promptPlaying());
    CHECK(!host.key(WheelAction::Next, true));
}
} // namespace

int main() {
    diagnostics();
    connectionErrors();
    transport(sampling());
    std::puts("PASS vehicle sampling, consent, movement, key routing, reconnect and heartbeat expiry");
}
