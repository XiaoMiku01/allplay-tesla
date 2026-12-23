#pragma once

#include "vehicle_link.h"
#include "vehicle_extras.h"
#include <cmath>

namespace allplay {

// Diagnostic records contain only fixed classifications and a relative age.
// Keep v18's "map" log label for LOC_geoLat/Lon. HwRaw is diagnostic only.
struct GpsPairInfo {
    const char *lat = nullptr, *lon = nullptr;
    bool valid = false;

    static const char *axis(double n, double limit, const char *issue) {
        if (issue) return issue;
        if (!std::isfinite(n)) return "nonfinite";
        if (std::abs(n) > limit) return "out_of_range";
        return n == 0 ? "zero" : "ok";
    }
    void check(double latitude, double longitude) {
        lat = axis(latitude, 90, lat);
        lon = axis(longitude, 180, lon);
        valid = std::abs(latitude) <= 90 && std::abs(longitude) <= 180 &&
                (latitude != 0 || longitude != 0);
    }
};

struct GpsSampleInfo {
    const char *stage = "off", *fix = nullptr, *timestamp = nullptr, *recheck = "skipped";
    bool hasAge = false;
    long long ageMs = 0;
    GpsPairInfo raw, map;
};

template<class Model>
const char *sampleGps(Model &model, uint64_t utcMs, LocationFix &result, GpsSampleInfo &info) {
    const int fix = model.flag("LOC_geoValidFix", &info.fix);
    if (!info.fix) info.fix = fix == 1 ? "true" : fix == 0 ? "false" : "invalid";
    const double seconds = model.number("LOC_geoTimestamp", &info.timestamp);
    LocationFix f;
    if (seconds > 0 && seconds <= 0xffffffffu) {
        f.utcMs = uint64_t(seconds) * 1000;
        info.hasAge = true;
        info.ageMs = static_cast<long long>(utcMs) - static_cast<long long>(f.utcMs);
        info.timestamp = "ok";
    } else if (!info.timestamp) {
        info.timestamp = std::isfinite(seconds) ? "out_of_range" : "nonfinite";
    }

    // The reference QtCar build publishes WGS-84 here, before the navigation estimate.
    f.latitude = model.number("LOC_geoLat", &info.map.lat);
    f.longitude = model.number("LOC_geoLon", &info.map.lon);
    info.map.check(f.latitude, f.longitude);
    if (fix != 1) return "valid_fix";
    if (!info.hasAge) return "timestamp";
    if (info.ageMs < -1000) return "future";
    if (info.ageMs > 3000) return "stale";
    if (!info.map.valid) return "geo_coordinates";
    f.altitudeM = model.number("LOC_geoElv");
    f.hdop = model.number("LOC_geoHDOP");
    double satellites = model.number("LOC_geoSatellitesInUse");
    if (satellites >= 1 && satellites <= 99) f.satellites = int(satellites);
    // parse_nmea_rmc already converts knots to m/s (x 0.514444).
    f.speedMps = model.number("LOC_geoSpd");
    if (f.speedMps >= 0.5 && f.speedMps <= 500 && model.flag("LOC_geoUsingTrueHeading") == 1)
        f.courseDeg = model.number("LOC_geoHdg");
    const char *issue = nullptr;
    if (model.number("LOC_geoTimestamp", &issue) != seconds) {
        info.recheck = issue ? issue : "changed";
        return "timestamp_recheck";
    }
    if (model.flag("LOC_geoValidFix", &issue) != 1) {
        info.recheck = issue ? issue : "false";
        return "fix_recheck";
    }
    info.recheck = "ok";
    f.valid = true;
    result = f;
    return "ready";
}

// Read from the GUI thread only. Invalid flags differ from false. Keep the
// sampling policy independent of Qt so it can run against a synthetic model.
template<class Model>
VehicleState sampleVehicle(Model &model, bool gps, uint64_t utcMs, uint32_t fields = 0,
                           GpsSampleInfo *diagnostics = nullptr, bool motion = false) {
    VehicleState state;
    if (diagnostics) *diagnostics = {};
    state.rightHandDrive = model.flag("VAPI_rightHandDrive");
    int day = model.flag("GUI_dayMode");
    if (day >= 0) state.night = !day;
    else {
        state.night = model.flag("VAPI_isNighttime");
        if (state.night < 0 && (day = model.flag("LOC_solarAngleDayMode")) >= 0)
            state.night = !day;
    }

    auto &status = state.status;
    status.requested = fields & statusFields;
    // QtCar passes ratedRange to distanceFromMiles() regardless of the
    // display units. Both HVAC readings are already in degrees Celsius.
    if (fields & (rangeFields | warningFields | maxRangeField)) {
        const double miles = model.number("VAPI_ratedRange");
        if (std::isfinite(miles) && miles >= 0) status.rangeKm = miles * 1.609344;
    }
    if (fields & outsideField) status.outsideC = model.number("HVAC_outsideTemp");
    if ((fields & insideField) && model.flag("HVAC_insideTempValid") == 1)
        status.insideC = model.number("HVAC_insideTemp");

    sampleExtras(model, state, motion, fields);
    if (!gps) return state;
    GpsSampleInfo info;
    info.stage = sampleGps(model, utcMs, state.fix, info);
    if (diagnostics) {
        // HwRaw may stay at (0, 0) even with a valid GNSS fix.
        const double lat = model.number("LOC_geoHwRawLat", &info.raw.lat);
        const double lon = model.number("LOC_geoHwRawLon", &info.raw.lon);
        info.raw.check(lat, lon);
        *diagnostics = info;
    }
    return state;
}
} // namespace allplay
