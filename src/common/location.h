#pragma once

#include <array>
#include <cstdint>
#include <functional>
#include <limits>
#include <string>
#include <utility>
#include <vector>

namespace allplay {

// WGS-84 coordinates, MSL altitude, true course over ground and the UTC
// timestamp of the fix (Unix milliseconds). Missing measurements stay blank.
struct LocationFix {
    static constexpr double missing = std::numeric_limits<double>::quiet_NaN();
    uint64_t utcMs = 0;
    double latitude = missing, longitude = missing;
    double altitudeM = missing, speedMps = missing, courseDeg = missing, hdop = missing;
    int satellites = -1;
    bool valid = false;
};

using LocationSource = std::function<bool(LocationFix&)>;

enum class PhoneState : uint8_t;
struct VehicleMotion {
    double speedMps = LocationFix::missing;
    uint64_t sampleMs = 0; // monotonic clock on the shared Linux host
    char gear = 0;
};
using MotionBatch = std::vector<VehicleMotion>;
using MotionSource = std::function<bool(MotionBatch&)>;
struct ProjectionServices {
    MotionSource motion;
    std::function<void()> resetMotion;
    std::function<void(PhoneState)> phone;
    bool gbConnectors = false;
};

constexpr uint32_t rangeFields = (1u << 3) | (1u << 11);
constexpr uint32_t outsideField = 1u << 4;
constexpr uint32_t insideField = 1u << 5;
constexpr uint32_t warningFields = (1u << 6) | (1u << 15);
constexpr uint32_t energyFields = 0x1fu << 21;
constexpr uint32_t maxRangeField = 1u << 30;
constexpr uint32_t statusFields = rangeFields | outsideField | insideField |
                                  warningFields | energyFields | maxRangeField;

struct VehicleStatus {
    double rangeKm = LocationFix::missing;
    double outsideC = LocationFix::missing;
    double insideC = LocationFix::missing;
    uint32_t requested = 0; // Input to the source, bit (1u << iAP2 parameter ID)
    double socPercent = LocationFix::missing, energyWh = LocationFix::missing;
    double capacityWh = LocationFix::missing, maxRangeKm = LocationFix::missing;
    int8_t charging = -1, rangeWarning = -1;
};

using StatusSource = std::function<bool(VehicleStatus&)>;

// Session diagnostics contain only fixed reason names, counts and masks of
// iAP2 parameter IDs. The masks do not include unrequested fields.
struct ReportHealth {
    const char* state = "idle";
    unsigned polls = 0, misses = 0;
    uint32_t valid = 0;
};

class StatusReporter {
public:
    static constexpr uint16_t start = 0xa100, update = 0xa101, stop = 0xa102;
    static constexpr uint16_t component = 4;
    static constexpr std::array<uint16_t, 8> fields = {3, 4, 5, 6, 11, 15, 21, 30};
    static constexpr std::array<uint16_t, 12> outputs = {3,4,5,6,11,15,21,22,23,24,25,30};
    using Values = std::vector<std::pair<uint16_t, uint32_t>>;

    bool subscribed() const { return requested_ != 0; }
    uint32_t requested() const { return requested_; }
    const ReportHealth& health() const { return health_; }
    void request(uint16_t id, const std::vector<uint8_t>& body, bool extended = true);
    Values poll(const StatusSource& read, uint64_t nowMs);

private:
    ReportHealth health_;
    uint32_t requested_ = 0, reported_ = 0;
    uint64_t nextMs_ = 0;
    std::array<uint32_t, outputs.size()> last_{};
    std::array<uint64_t, outputs.size()> refreshMs_{};
};

// One subscription per negotiated iAP2 session. All calls on its I/O thread.
class LocationReporter {
public:
    static constexpr uint16_t start = 0xfffa, update = 0xfffb, stop = 0xfffc;
    static constexpr uint16_t component = 0;

    bool subscribed() const { return requested() != 0; }
    uint16_t requested() const {
        return (gga_.requested ? 2 : 0) | (rmc_.requested ? 4 : 0) | (speed_.requested ? 16 : 0);
    }
    unsigned speedReports() const { return speedReports_; }
    unsigned speedOnly() const { return speedOnly_; }
    const ReportHealth& health() const { return health_; }
    void request(uint16_t id, const std::vector<uint8_t>& body, bool extended = true);
    std::vector<std::string> poll(const LocationSource& read, uint64_t nowMs, uint64_t utcMs,
                                  const MotionSource& motion = {});

private:
    ReportHealth health_;
    struct Sentence {
        bool requested = false;
        uint32_t intervalMs = 1000;
        uint64_t nextMs = 0;
        uint64_t lastFixMs = 0;
    };
    Sentence gga_, rmc_, speed_;
    unsigned speedReports_ = 0, speedOnly_ = 0;

    // Per subscription, on the I/O thread. Only the previous point stays in
    // memory. The log contains distances, durations and counters, never points.
    struct PositionTrace {
        struct Window {
            uint64_t vehicleMs = 0, longestSameMs = 0;
            double vehicleM = 0, pathM = 0, maxStepM = 0;
            unsigned fixes = 0, gga = 0, rmc = 0, reports = 0, gaps = 0, errors = 0;
        } window;
        VehicleMotion lastMotion;
        uint64_t lastUtc = 0, lastMono = 0, sameMs = 0, sameSince = 0, movingMs = 0;
        double lat = 0, lon = 0, stepM = -1, movingM = 0;
        uint64_t lastLog = 0;
        enum class Issue { Normal, Lost, Clock, Stuck } issue = Issue::Normal, logged = Issue::Normal;
        bool started = false;

        void motion(const VehicleMotion& sample);
        void position(const LocationFix& fix, uint32_t generated, bool failed,
                      uint64_t nowMs, uint64_t intervalMs);
    } trace_;
};

// A queued report is not proof the phone consumed it. Keep link write
// failures separate from successful submissions to the local iAP2 queue.
struct ReportTrace {
    unsigned gpsQueued = 0, statusQueued = 0, writeFailures = 0;
    uint64_t nextLogMs = 0;
    void log(uint64_t nowMs, const char* phase, const LocationReporter& gps,
             const StatusReporter& status, bool force = false);
};

} // namespace allplay
