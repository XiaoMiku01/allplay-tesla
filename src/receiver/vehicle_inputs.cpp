#include "vehicle_inputs.h"
#include <algorithm>
#include <cmath>
#include <cstdio>

namespace allplay {
using namespace std::chrono_literals;
using core::MediaKey;

void VehicleInputs::configure(core::airplay::ReceiverConfig &config) {
    player = config.parkVideo;
    config.readRightHandDrive = [this] { return rhd.load(); };
    // This package targets the CN Model 3 with the GB/T charge port.
    config.projectionServices.gbConnectors = true;
    config.projectionServices.phone = [this](PhoneState next) {
        phone.store(next);
    };
    config.projectionServices.resetMotion = [this] {
        std::lock_guard<std::mutex> lock(mutex);
        motionRequested = {};
        samples.clear();
    };
    config.projectionServices.motion = [this](MotionBatch &result) {
        std::lock_guard<std::mutex> lock(mutex);
        motionRequested = Clock::now();
        result.clear();
        samples.swap(result);
        return !result.empty();
    };
    config.locationFix = [this](LocationFix &result) {
        std::unique_lock<std::mutex> lock(mutex);
        requested = Clock::now();
        const auto age = requested - sampled;
        const bool stale = age > 600ms;
        const bool ok = latest.valid && !stale;
        if (ok) result = latest;

        const auto stage = ok ? GpsRead::Ready : !gpsSnapshots ? GpsRead::Waiting :
                           stale ? GpsRead::Stale : GpsRead::Missing;
        const auto index = static_cast<unsigned>(stage);
        if (requested < nextGpsLog[index]) return ok;
        nextGpsLog[index] = requested + 10s;
        const unsigned snapshots = gpsSnapshots, fixes = fixSnapshots;
        const int hasFix = latest.valid;
        lock.unlock();
        static constexpr const char *names[] = {
            "waiting_snapshot", "missing_fix", "stale_snapshot", "ready"
        };
        static_assert(sizeof(names) / sizeof(*names) == static_cast<unsigned>(GpsRead::Count));
        const long long ageMs = snapshots ?
            std::chrono::duration_cast<std::chrono::milliseconds>(age).count() : -1;
        std::fprintf(stderr, "[iAP2] gps receiver stage=%s snapshots=%u fix_snapshots=%u "
                             "has_fix=%d snapshot_age_ms=%lld\n",
                     names[index], snapshots, fixes, hasFix, ageMs);
        return ok;
    };
    config.vehicleStatus = [this](VehicleStatus &result) {
        std::lock_guard<std::mutex> lock(mutex);
        statusRequested = Clock::now();
        fields = result.requested & statusFields;
        if (!fields || fields != status.requested || statusRequested - sampled > 600ms) return false;
        result = status;
        return true;
    };
    link.request(0, false);
}

namespace {
uint64_t clockMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}
}

void VehicleInputs::parkView(bool visible) {
    viewVisible = visible;
    if (!visible) revokePark();
}

void VehicleInputs::revokePark() {
    if (permit) {
        player->permitUntil(0);
        std::fputs("[ParkVideo] vehicle_allowed=0\n", stderr);
    }
    parkedSince = permit = 0;
}

void VehicleInputs::observePark(const VehicleMotion& m) {
    const auto now = clockMs();
    if (!m.sampleMs || m.gear != 'P' || m.speedMps != 0 ||
        m.sampleMs > now || now - m.sampleMs > 250) {
        revokePark();
        return;
    }
    // Require distinct fresh samples to enter. One bad reading revokes
    // immediately. Deadlines use the sender's timestamp, never dequeue time.
    if ((permit && now >= permit) || m.sampleMs < parkedSince) revokePark();
    if (!parkedSince || (!permit && m.sampleMs - parkedSince > 425)) parkedSince = m.sampleMs;
    if (m.sampleMs - parkedSince < 75) return;
    if (!permit) std::fputs("[ParkVideo] vehicle_allowed=1 park=1 speed_zero=1\n", stderr);
    permit = m.sampleMs + 425;
    player->permitUntil(permit);
}

void VehicleInputs::clear() {
    revokePark();
    parkKeyDown = false;
    prompt.clear();
    std::lock_guard<std::mutex> lock(mutex);
    latest = {};
    samples.clear();
    motionRequested = {};
    phone.store(PhoneState::None);
    phoneDown = false;
    gpsSnapshots = fixSnapshots = 0;
    status = {};
    fields = 0;
    requested = sampled = statusRequested = {};
    night = -1;
    mediaDown = voiceDown = false;
}

void VehicleInputs::poll(core::airplay::Receiver &rx) {
    const auto current = rx.controlsGeneration();
    if (generation != current) {
        clear();
        generation = current;
    }
    bool wantFix, wantMotion;
    uint32_t requestedFields;
    {
        std::lock_guard<std::mutex> lock(mutex);
        // Only subscribed iAP2 messages renew these independent requests.
        wantFix = current && requested != Clock::time_point{} && Clock::now() - requested < 1200ms;
        if (!wantFix) {
            latest = {};
            gpsSnapshots = fixSnapshots = 0;
        }
        if (!current || Clock::now() - statusRequested >= 1500ms) {
            fields = 0;
            status = {};
        }
        requestedFields = fields;
        wantMotion = current && motionRequested != Clock::time_point{} &&
                     Clock::now() - motionRequested < 1200ms;
        if (!wantMotion) samples.clear();
    }
    const bool parkRequested = player && viewVisible && current &&
                               rx.sessionActive() && phone.load() == PhoneState::None;
    if (!parkRequested || (permit && clockMs() >= permit)) revokePark();
    link.request(current, wantFix, rx.sessionActive(), requestedFields, prompt.active(),
                 wantMotion || parkRequested, phone.load());
    VehicleMessage message;
    for (int i = 0; i < 32 && link.receive(message); ++i) {
        if (message.kind == VehicleMessage::State) {
            const auto &state = message.state;
            if (parkRequested && link.ready()) observePark(state.motion);
            if (state.rightHandDrive == 0 || state.rightHandDrive == 1)
                rhd = state.rightHandDrive != 0;
            if (current && state.night >= 0 && state.night <= 1 && night != state.night &&
                rx.setNightMode(state.night != 0, current)) night = state.night;
            if (wantFix || requestedFields || wantMotion) {
                std::lock_guard<std::mutex> lock(mutex);
                if (wantMotion && motionRequested != Clock::time_point{}) {
                    const auto &m = state.motion;
                    if (!samples.empty() && samples.back().gear != m.gear) samples.clear();
                    if (m.sampleMs && m.gear && std::isfinite(m.speedMps) && m.speedMps >= 0 &&
                        m.speedMps <= 112 && (m.gear != 'P' || m.speedMps == 0)) {
                        if (samples.size() >= 8) samples.erase(samples.begin());
                        samples.push_back(m);
                    } else samples.clear();
                }
                if (!wantFix && !requestedFields) continue;
                sampled = Clock::now();
                latest = state.fix;
                if (wantFix) {
                    ++gpsSnapshots;
                    if (latest.valid) ++fixSnapshots;
                }
                status = state.status;
            }
            continue;
        }
        if (!current) continue;
        if (message.action == WheelAction::PlayPause || message.action == WheelAction::Previous ||
            message.action == WheelAction::Next) {
            if (parkKeyDown) {
                if (!message.down) parkKeyDown = false;
                continue;
            }
            if (message.down && !mediaDown && permit && player->allowed()) {
                const auto p = player->state();
                if (p.active) {
                    parkKeyDown = true;
                    if (message.action == WheelAction::PlayPause) player->play(!p.playWhenReady);
                    else player->seek(std::max(0.0, p.position +
                                      (message.action == WheelAction::Previous ? -15 : 15)));
                    continue;
                }
            }
        }
        MediaKey key;
        switch (message.action) {
        case WheelAction::Previous: key = MediaKey::PreviousTrack; break;
        case WheelAction::Next: key = MediaKey::NextTrack; break;
        case WheelAction::PlayPause: key = MediaKey::PlayPause; break;
        case WheelAction::Voice: key = MediaKey::Siri; break;
        case WheelAction::PhoneAccept:
        case WheelAction::PhoneEnd: {
            const bool accept = message.action == WheelAction::PhoneAccept;
            const auto expected = accept ? PhoneState::Ringing : PhoneState::Active;
            key = accept ? MediaKey::PhoneAccept : MediaKey::PhoneEnd;
            if (message.down) {
                if (phoneDown || phone.load() != expected) continue;
                if (rx.sendMediaKey(key, true, current)) {
                    phoneDown = true;
                    phoneKey = key;
                }
            } else if (phoneDown && rx.sendMediaKey(phoneKey, false, current)) {
                phoneDown = false;
            }
            continue;
        }
        default: continue;
        }
        bool &down = key == MediaKey::Siri ? voiceDown : mediaDown;
        if (message.down != down && rx.sendMediaKey(key, message.down, current)) down = message.down;
    }
    if (!link.ready()) revokePark();
    if (!link.linked()) {
        // If the GUI disappears mid-gesture, release without replaying a press.
        if (current && mediaDown) rx.sendMediaKey(MediaKey::PlayPause, false, current);
        if (current && voiceDown) rx.sendMediaKey(MediaKey::Siri, false, current);
        if (current && phoneDown) rx.sendMediaKey(phoneKey, false, current);
        clear();
    }
}
} // namespace allplay
