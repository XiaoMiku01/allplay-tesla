#include "location.h"
#include "iap2/wire.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <ctime>
#include <iomanip>
#include <locale>
#include <sstream>

namespace allplay {
namespace {

const char* invalidFix(const LocationFix& fix, uint64_t utcMs)
{
    if (!fix.valid || !fix.utcMs || !utcMs) return "no_fix";
    if (fix.utcMs > utcMs ? fix.utcMs - utcMs > 1000 : utcMs - fix.utcMs > 3000) return "stale";
    if (!(std::abs(fix.latitude) <= 90 && std::abs(fix.longitude) <= 180) ||
        (fix.latitude == 0 && fix.longitude == 0)) return "invalid";
    return nullptr;
}

void coordinate(std::ostream& out, double degrees, bool latitude)
{
    // Round first so 59.999999 minutes carries into the next degree.
    constexpr int units = 100000;
    const int value = int(std::lround(std::abs(degrees) * 60 * units));
    out << std::setfill('0') << std::setw(latitude ? 2 : 3) << value / (60 * units)
        << std::setw(2) << (value / units) % 60 << '.' << std::setw(5) << value % units
        << ',' << (latitude ? (degrees < 0 ? 'S' : 'N') : (degrees < 0 ? 'W' : 'E'));
}

std::string sentence(const std::string& body)
{
    unsigned checksum = 0;
    for (unsigned char c : body) checksum ^= c;
    std::ostringstream line;
    line.imbue(std::locale::classic());
    line << '$' << body << '*' << std::uppercase << std::hex
         << std::setw(2) << std::setfill('0') << checksum << "\r\n";
    return line.str();
}

std::string nmea(const LocationFix& f, bool gga)
{
    const std::time_t timestamp = std::time_t(f.utcMs / 1000);
    std::tm utc{};
    if (!gmtime_r(&timestamp, &utc)) return {};
    std::ostringstream s;
    s.imbue(std::locale::classic());
    s << std::fixed << std::setfill('0') << (gga ? "GPGGA," : "GPRMC,")
      << std::put_time(&utc, "%H%M%S") << '.' << std::setw(3) << f.utcMs % 1000
      << (gga ? "," : ",A,");
    coordinate(s, f.latitude, true);
    s << ',';
    coordinate(s, f.longitude, false);
    if (gga) {
        s << ",1,";
        if (f.satellites > 0 && f.satellites <= 99) s << std::setw(2) << f.satellites;
        s << ',';
        if (f.hdop > 0 && f.hdop < 100) s << std::setprecision(1) << f.hdop;
        s << ',';
        if (f.altitudeM >= -1000 && f.altitudeM <= 20000) s << std::setprecision(1) << f.altitudeM;
        s << ",M,,M,,";
    } else {
        s << ',';
        if (f.speedMps >= 0 && f.speedMps <= 500)
            s << std::setprecision(2) << f.speedMps * 3600 / 1852;
        s << ',';
        if (f.courseDeg >= 0 && f.courseDeg < 360)
            s << std::setprecision(1) << (f.courseDeg >= 359.95 ? 0.0 : f.courseDeg);
        s << ',' << std::put_time(&utc, "%d%m%y") << ",,,A";
    }
    return sentence(s.str());
}

// PASCD carries a single gear for the entire batch. Keep the latest
// uninterrupted run so a gear change cannot relabel earlier motion.
std::string speedSentence(const MotionBatch& batch, uint64_t nowMs, uint64_t lastMs,
                          size_t& accepted)
{
    if (batch.empty()) return {};
    const auto& last = batch.back();
    if (last.sampleMs > nowMs || nowMs - last.sampleMs > 600) return {};
    if (last.gear != 'P' && last.gear != 'R' && last.gear != 'N' && last.gear != 'D') return {};
    auto first = batch.end();
    while (first != batch.begin()) {
        const auto& sample = *(first - 1);
        if (sample.gear != last.gear || sample.sampleMs <= lastMs ||
            sample.sampleMs > nowMs || nowMs - sample.sampleMs > 1500 ||
            (first != batch.end() && sample.sampleMs >= first->sampleMs) ||
            !(sample.speedMps >= 0 && sample.speedMps <= 500)) break;
        --first;
    }
    if (first == batch.end()) return {};
    accepted = size_t(batch.end() - first);
    std::ostringstream s;
    s.imbue(std::locale::classic());
    s << "PASCD," << std::fixed << std::setprecision(3) << first->sampleMs / 1000.0
      << ",C," << last.gear << ",0," << (batch.end() - first);
    for (auto it = first; it != batch.end(); ++it) {
        s << ',' << std::setprecision(2) << (it->sampleMs - first->sampleMs) / 1000.0
          << ',' << std::setprecision(3) << it->speedMps;
    }
    return sentence(s.str());
}

bool statusValue(const VehicleStatus& s, uint16_t id, uint32_t& encoded)
{
    const bool capacity = s.capacityWh >= 1 && s.capacityWh <= UINT32_MAX;
    const bool energy = s.energyWh >= 0 && s.energyWh <= UINT32_MAX &&
                        (!capacity || s.energyWh <= s.capacityWh);
    double value;
    switch (id) {
    case 3: case 11: case 30:
        value = id == 30 ? s.maxRangeKm : s.rangeKm;
        if (!(value >= 0 && value <= UINT16_MAX) || (id == 30 && value < 1)) return false;
        break;
    case 4: case 5:
        value = id == 4 ? s.outsideC : s.insideC;
        if (!(value >= INT16_MIN && value <= INT16_MAX)) return false;
        encoded = uint16_t(std::lround(value)); // preserve signed Celsius on the wire
        return true;
    case 6: case 15: case 25:
        value = id == 25 ? s.charging : s.rangeWarning;
        if (value != 0 && value != 1) return false;
        break;
    case 21:
        if (!energy && !capacity) return false;
        value = 0; // minimum usable charge in Wh
        break;
    case 22:
        if (!energy) return false;
        value = s.energyWh;
        break;
    case 23:
        if (!capacity) return false;
        value = s.capacityWh;
        break;
    case 24:
        if (!(s.socPercent >= 0 && s.socPercent <= 100)) return false;
        value = s.socPercent * 1000;
        break;
    default: return false;
    }
    encoded = uint32_t(std::llround(value));
    return true;
}

} // namespace

void StatusReporter::request(uint16_t id, const std::vector<uint8_t>& body, bool extended)
{
    if (id != start && id != stop) return;
    *this = {};
    health_.state = "stop";
    if (id == stop) return;
    health_.state = "malformed";
    std::vector<core::iap2::Param> params;
    if (!core::iap2::parseParams(body.data(), body.size(), &params)) return;
    uint32_t mask = 0;
    for (const auto& p : params) {
        if (std::find(outputs.begin(), outputs.end(), p.id) == outputs.end()) continue;
        if (!extended && !((1u << p.id) & (rangeFields | insideField | outsideField))) continue;
        if (!p.payload.empty()) return;
        // Selector 21 is ElectricChargeInfo. Also honor individual selectors.
        mask |= p.id == 21 ? energyFields : 1u << p.id;
    }
    requested_ = mask;
    health_.state = subscribed() ? "start" : body.empty() ? "empty" : "unsupported";
}

StatusReporter::Values StatusReporter::poll(const StatusSource& read, uint64_t nowMs)
{
    if (!subscribed() || nowMs < nextMs_) return {};
    nextMs_ = nowMs + 1000;
    ++health_.polls;
    health_.valid = 0;
    VehicleStatus status;
    status.requested = requested_;
    if (!read || !read(status)) {
        health_.state = "unavailable";
        ++health_.misses;
        return {};
    }
    Values changes;
    for (size_t i = 0; i < outputs.size(); ++i) {
        const uint16_t id = outputs[i];
        const uint32_t bit = 1u << id;
        uint32_t encoded;
        if (!(requested_ & bit) || !statusValue(status, id, encoded)) continue;
        health_.valid |= bit;
        if ((reported_ & bit) && last_[i] == encoded && nowMs < refreshMs_[i]) continue;
        changes.emplace_back(id, encoded);
        refreshMs_[i] = nowMs + 30000;
        last_[i] = encoded;
    }
    reported_ = health_.valid;
    health_.state = !changes.empty() ? "ready" : health_.valid ? "unchanged" : "invalid";
    if (!health_.valid) ++health_.misses;
    return changes;
}

void LocationReporter::request(uint16_t id, const std::vector<uint8_t>& body, bool extended)
{
    if (id != start && id != stop) return;
    *this = {};
    health_.state = "stop";
    if (id == stop) return;

    using namespace core::iap2;
    health_.state = "malformed";
    std::vector<Param> params;
    if (!parseParams(body.data(), body.size(), &params)) return;
    Sentence gga, rmc, speed;
    bool seenZero = false;
    for (const auto& p : params) {
        if (p.id == 0) {
            if (seenZero) return;
            seenZero = true;
            // The Wi-Fi StartLocationInformation capture has a two-byte
            // component ID here, distinct from the legacy u32 interval.
            if (p.payload.size() == 2) {
                if (paramU16(p) != component) {
                    health_.state = "wrong_component";
                    return;
                }
                continue;
            }
        }
        if (p.id == 1 || p.id == 2 || (extended && p.id == 4)) {
            if (!p.payload.empty()) return;
            (p.id == 1 ? gga : p.id == 2 ? rmc : speed).requested = true;
        } else if (p.id == 0 || p.id == 0x8000 || p.id == 0x8001 || p.id == 0x8002 || p.id == 0x8004) {
            // Older phones use one minimum interval, newer ones can request
            // individual sentences at different rates. Intervals alone do
            // not grant permission to send a sentence.
            bool ok = false;
            const auto ms = paramU32(p, &ok);
            if (!ok) return;
            const bool common = p.id == 0 || p.id == 0x8000;
            if (common || p.id == 0x8001) gga.intervalMs = std::max(gga.intervalMs, ms);
            if (common || p.id == 0x8002) rmc.intervalMs = std::max(rmc.intervalMs, ms);
            if (common || p.id == 0x8004) speed.intervalMs = std::max(speed.intervalMs, ms);
        }
    }
    gga_ = gga;
    rmc_ = rmc;
    speed_ = speed;
    health_.state = subscribed() ? "start" : body.empty() ? "empty" : "unsupported";
}

void LocationReporter::PositionTrace::motion(const VehicleMotion& sample)
{
    // PASCD uses VAPI_vehicleSpeed, independent of the GNSS speed in RMC.
    // Integrate only measured intervals. Don't extrapolate across missed
    // samples, gear changes, stale data or a new subscription.
    const auto prev = lastMotion;
    lastMotion = sample;
    if (!prev.sampleMs || prev.gear != sample.gear || sample.sampleMs <= prev.sampleMs ||
        sample.sampleMs - prev.sampleMs > 500) {
        movingMs = 0;
        movingM = 0;
        return;
    }
    const auto dt = sample.sampleMs - prev.sampleMs;
    const double meters = (sample.speedMps + prev.speedMps) * 0.0005 * dt;
    window.vehicleMs += dt;
    window.vehicleM += meters;
    if (!lastUtc || prev.sampleMs < sameSince || sample.gear == 'P' ||
        std::min(sample.speedMps, prev.speedMps) < 1.0) {
        movingMs = 0;
        movingM = 0;
        return;
    }
    movingMs += dt;
    movingM += meters;
}

void LocationReporter::PositionTrace::position(const LocationFix& fix, uint32_t generated,
                                                bool failed, uint64_t nowMs, uint64_t intervalMs)
{
    const bool encoded = (generated & 6) != 0;
    const bool backwards = lastUtc && (nowMs < lastMono || (fix.utcMs && fix.utcMs < lastUtc));
    const auto limit = 2 * intervalMs + 1000;
    const bool gap = lastUtc && !backwards &&
        (nowMs - lastMono > limit || (encoded && fix.utcMs - lastUtc > limit));
    if (failed || backwards || gap) {
        if (gap) ++window.gaps;
        if (failed || backwards) ++window.errors;
        lastUtc = sameMs = movingMs = 0;
        movingM = lat = lon = 0;
        stepM = -1;
        issue = backwards ? Issue::Clock : Issue::Lost;
    }
    if (encoded) {
        ++window.reports;
        window.gga += (generated & 2) != 0;
        window.rmc += (generated & 4) != 0;
    }
    // GGA and RMC can be due separately for the same fix. Count its
    // displacement once and compare at the precision encoded on the wire.
    if (encoded && fix.utcMs > lastUtc) {
        ++window.fixes;
        constexpr double units = 60.0 * 100000;
        const auto latitude = std::round(fix.latitude * 60 * 100000) / units;
        const auto longitude = std::round(fix.longitude * 60 * 100000) / units;
        if (lastUtc) {
            constexpr double rad = 3.141592653589793 / 180;
            const double dlon = std::remainder(longitude - lon, 360.0);
            stepM = 6371000 * rad * std::hypot(latitude - lat,
                        dlon * std::cos((latitude + lat) * 0.5 * rad));
            window.pathM += stepM;
            window.maxStepM = std::max(window.maxStepM, stepM);
        }
        if (!lastUtc || latitude != lat || longitude != lon) {
            sameSince = nowMs;
            sameMs = movingMs = 0;
            movingM = 0;
        } else {
            sameMs += fix.utcMs - lastUtc;
            window.longestSameMs = std::max(window.longestSameMs, sameMs);
        }
        lastUtc = fix.utcMs;
        lastMono = nowMs;
        lat = latitude;
        lon = longitude;
        const bool fresh = lastMotion.sampleMs && lastMotion.sampleMs <= nowMs &&
                           nowMs - lastMotion.sampleMs <= 1500;
        // A parked vehicle or a session without PASCD cannot trigger this.
        if (!backwards) issue = fresh && sameMs >= 5000 && movingMs >= 3000 && movingM >= 10
                              ? Issue::Stuck : Issue::Normal;
    }
    const uint64_t elapsed = started && nowMs >= lastLog ? nowMs - lastLog : 0;
    if (started && nowMs >= lastLog && elapsed < (issue == logged ? 10000u : 1000u)) return;
    const char* state = issue == Issue::Lost ? "no_fix" : issue == Issue::Clock ? "time_back" :
                        issue == Issue::Stuck ? "stuck_suspect" : sameMs ? "unchanged" : "ok";
    const long long vehicleAge = lastMotion.sampleMs && lastMotion.sampleMs <= nowMs
                               ? static_cast<long long>(nowMs - lastMotion.sampleMs) : -1;
    std::fprintf(stderr, "[iAP2] gps progress state=%s mono_ms=%llu window_ms=%llu "
        "position_reports=%u gga=%u rmc=%u fixes=%u errors=%u gaps=%u "
        "step_m=%.2f max_step_m=%.2f path_m=%.2f same_ms=%llu max_same_ms=%llu "
        "vehicle_m=%.2f vehicle_ms=%llu vehicle_age_ms=%lld moving_same_m=%.2f moving_same_ms=%llu\n",
        state, (unsigned long long)nowMs, (unsigned long long)elapsed, window.reports,
        window.gga, window.rmc, window.fixes, window.errors, window.gaps, stepM,
        window.maxStepM, window.pathM, (unsigned long long)sameMs,
        (unsigned long long)window.longestSameMs, window.vehicleM,
        (unsigned long long)window.vehicleMs, vehicleAge, movingM, (unsigned long long)movingMs);
    started = true;
    lastLog = nowMs;
    logged = issue;
    window = {};
}

std::vector<std::string> LocationReporter::poll(const LocationSource& read, uint64_t nowMs, uint64_t utcMs,
                                                const MotionSource& motion)
{
    auto due = [nowMs](const Sentence& s) { return s.requested && nowMs >= s.nextMs; };
    const bool positionDue = due(gga_) || due(rmc_);
    if (!positionDue && !due(speed_)) return {};
    ++health_.polls;
    health_.valid = 0;
    std::vector<std::string> lines;
    LocationFix fix;
    bool failed = false;
    if (positionDue) {
        const char* problem = read && read(fix) ? invalidFix(fix, utcMs) : "unavailable";
        failed = problem != nullptr;
        health_.state = problem ? problem : "duplicate";
        if (problem) ++health_.misses;
        else for (auto* s : {&gga_, &rmc_}) {
            if (!due(*s) || fix.utcMs <= s->lastFixMs) continue;
            auto line = nmea(fix, s == &gga_);
            if (line.empty()) { health_.state = "encoding_failed"; failed = true; continue; }
            health_.valid |= s == &gga_ ? 2 : 4;
            lines.push_back(std::move(line));
            s->lastFixMs = fix.utcMs;
            s->nextMs = nowMs + s->intervalMs;
        }
    }
    // A valid speed batch is independent of a position fix, including in tunnels.
    if (due(speed_)) {
        MotionBatch batch;
        std::string line;
        size_t accepted = 0;
        if (motion && motion(batch)) line = speedSentence(batch, nowMs, speed_.lastFixMs, accepted);
        if (!line.empty()) {
            if (gga_.requested || rmc_.requested)
                for (size_t i = batch.size() - accepted; i < batch.size(); ++i) trace_.motion(batch[i]);
            if (lines.empty()) ++speedOnly_;
            ++speedReports_;
            health_.valid |= 16;
            lines.push_back(std::move(line));
            speed_.lastFixMs = batch.back().sampleMs;
            speed_.nextMs = nowMs + speed_.intervalMs;
        } else {
            // The first read wakes the source, including after long requested intervals.
            speed_.nextMs = nowMs + 150;
            if (!positionDue) {
                health_.state = "motion_unavailable";
                ++health_.misses;
            }
        }
    }
    if (positionDue) {
        const auto interval = std::min(gga_.requested ? gga_.intervalMs : UINT32_MAX,
                                       rmc_.requested ? rmc_.intervalMs : UINT32_MAX);
        trace_.position(fix, health_.valid, failed, nowMs, interval);
    }
    if (!lines.empty()) health_.state = "ready";
    return lines;
}

void ReportTrace::log(uint64_t nowMs, const char* phase, const LocationReporter& gps,
                      const StatusReporter& status, bool force)
{
    if (!force && nowMs < nextLogMs) return;
    nextLogMs = nowMs + 30000;
    const auto& g = gps.health();
    const auto& s = status.health();
    std::fprintf(stderr,
        "[iAP2] reports phase=%s gps=%s requested=0x%x valid=0x%x polls=%u misses=%u queued_0xfffb=%u "
        "vehicle=%s requested=0x%x valid=0x%x polls=%u misses=%u queued_0xa101=%u write_failures=%u "
        "pascd=%u pascd_only=%u\n",
        phase, g.state, unsigned(gps.requested()), unsigned(g.valid), g.polls, g.misses, gpsQueued,
        s.state, unsigned(status.requested()), unsigned(s.valid), s.polls, s.misses, statusQueued, writeFailures,
        gps.speedReports(), gps.speedOnly());
}

} // namespace allplay
