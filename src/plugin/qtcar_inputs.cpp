#include "qtcar_inputs.h"
#include "vehicle_sample.h"
#include <QtCore/QDateTime>
#include <QtCore/QObject>
#include <QtCore/QPointer>
#include <chrono>
#include <cstdio>
#include <string_view>

namespace allplay {
namespace {
struct Model {
    int flag(const char *name, const char **issue = nullptr) const {
        const auto value = readQtCarValue(name, issue);
        if (value.type() == QVariant::Bool) return int(value.toBool());
        if (issue && !*issue) *issue = value.isValid() ? "not_bool" : "invalid";
        return -1;
    }
    double number(const char *name, const char **issue = nullptr) const {
        bool ok = false;
        const auto value = readQtCarValue(name, issue);
        const double n = value.toDouble(&ok);
        if (!ok && issue && !*issue) *issue = value.isValid() ? "not_numeric" : "invalid";
        return ok ? n : LocationFix::missing;
    }
};

struct GpsTrace {
    using Clock = std::chrono::steady_clock;
    Clock::time_point last{};
    std::string_view stage;
    unsigned samples = 0, rawOk = 0, mapOk = 0, ready = 0, failed = 0;
    bool raw = false, map = false, published = false;

    void record(const GpsSampleInfo &info, bool valid, bool sent) {
        ++samples;
        rawOk += info.raw.valid;
        mapOk += info.map.valid;
        ready += valid;
        failed += !sent;
        const auto now = Clock::now();
        const bool changed = stage != info.stage || raw != info.raw.valid ||
                             map != info.map.valid || published != sent;
        if (samples > 1 && now - last < std::chrono::seconds(changed ? 1 : 10)) return;
        last = now;
        stage = info.stage;
        raw = info.raw.valid;
        map = info.map.valid;
        published = sent;
        char age[32] = "na";
        if (info.hasAge) std::snprintf(age, sizeof age, "%lld", info.ageMs);
        std::fprintf(stderr, "AllPlay GPS view stage=%s fix=%s timestamp=%s age_ms=%s "
                     "raw=%d raw_lat=%s raw_lon=%s map=%d map_lat=%s map_lon=%s "
                     "recheck=%s has_fix=%d queued=%d samples=%u raw_ok=%u map_ok=%u "
                     "ready=%u queue_failures=%u\n",
                     info.stage, info.fix, info.timestamp, age, int(raw), info.raw.lat,
                     info.raw.lon, int(map), info.map.lat, info.map.lon, info.recheck,
                     int(valid), int(sent), samples, rawOk, mapOk, ready, failed);
    }
};

// The receiver separately requires fresh samples throughout playback.
struct VehicleTrace {
    using Clock = std::chrono::steady_clock;
    Clock::time_point next{};
    uint32_t last = 0;
    bool speedRequested = false;

    void record(const VehicleState &state, bool speed) {
        const auto &s = state.status;
        const auto &m = state.motion;
        const auto now = Clock::now();
        if (now < next && last == s.requested && speedRequested == speed) return;
        last = s.requested;
        speedRequested = speed;
        next = now + std::chrono::seconds(15);
        const bool motionOk = std::isfinite(m.speedMps) && m.gear;
        const bool parked = motionOk && m.gear == 'P' && m.speedMps == 0;
        std::fprintf(stderr, "AllPlay vehicle view request=0x%x motion_requested=%d "
                     "speed_valid=%d gear_valid=%d park_confirmed=%d "
                     "soc_valid=%d wh_valid=%d capacity_valid=%d charging_valid=%d "
                     "warning_valid=%d max_range_valid=%d\n", unsigned(last), int(speed),
                     int(std::isfinite(m.speedMps)), int(m.gear != 0), int(parked),
                     int(std::isfinite(s.socPercent)), int(std::isfinite(s.energyWh)),
                     int(std::isfinite(s.capacityWh)), int(s.charging >= 0),
                     int(s.rangeWarning >= 0), int(std::isfinite(s.maxRangeKm)));
    }
};

class QtCarInputs final : public QObject {
    VehicleLink host;
    Model model;
    GpsTrace gpsTrace;
    VehicleTrace vehicleTrace;
    QPointer<QObject> steering;
    uint64_t session = 0;
    bool captured = false;

    static bool sendKey(void *opaque, WheelAction action, bool down) {
        auto &self = *static_cast<QtCarInputs *>(opaque);
        return self.session && self.session == self.host.session() && self.host.key(action, down);
    }
    void timerEvent(QTimerEvent *) override {
        if (host.pollHost()) {
            const bool gps = host.wantsLocation();
            const bool motion = host.wantsMotion();
            const bool active = host.session() != 0;
            if (session != host.session()) vehicleTrace = {};
            if (!gps || session != host.session()) gpsTrace = {};
            GpsSampleInfo info;
            const auto state = sampleVehicle(model, gps, QDateTime::currentMSecsSinceEpoch(),
                                             host.requestedStatus(), gps ? &info : nullptr,
                                             active);
            const bool sent = host.publish(state);
            if (active) vehicleTrace.record(state, motion);
            if (gps) gpsTrace.record(info, state.fix.valid, sent);
        }
        if (session != host.session() || captured != host.ownsMedia()) {
            if (captured) setSteeringConnected(steering, false);
            session = host.session();
            captured = host.ownsMedia();
        }
        // Recheck late QtCar bindings only while the link owns media.
        if (captured) setSteeringConnected(steering, true, host.promptPlaying(), host.phoneState());
    }
public:
    explicit QtCarInputs(QObject *parent)
        : QObject(parent), steering(installSteeringControls(this, sendKey, this)) {
        std::fputs("AllPlay GPS view diagnostics=v26 source=LOC_geoLat/Lon motion=1 ev=1 calls=1\n", stderr);
        host.pollHost();
        startTimer(50);
    }
    ~QtCarInputs() override { setSteeringConnected(steering, false); }
    const VehicleLink &link() const { return host; }
};
} // namespace

const VehicleLink &installQtCarInputs(QObject *parent) { return (new QtCarInputs(parent))->link(); }
} // namespace allplay
