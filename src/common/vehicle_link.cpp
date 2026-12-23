#include "vehicle_link.h"

#include <chrono>
#include <cstdio>

namespace allplay {
namespace {
constexpr int timeoutMs = 750;
constexpr uint32_t version = 0x41505604;

int64_t now() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

// Use fixed-width integers on the wire. Never deserialize bytes into a bool
// or enum, and never let stale keys survive receiver or session replacement.
struct Header {
    uint32_t protocol = version, flags = 0;
    int64_t timestamp = now();
    uint64_t generation = 0;
};
struct Update {
    Header header;
    uint64_t utcMs = 0;
    double latitude = 0, longitude = 0, altitude = 0, speed = 0, course = 0, hdop = 0;
    double rangeKm = LocationFix::missing, outsideC = LocationFix::missing, insideC = LocationFix::missing;
    int32_t satellites = -1;
    int8_t rhd = -1, night = -1;
    uint8_t action = 0, down = 0;
    double soc = LocationFix::missing, energy = LocationFix::missing;
    double capacity = LocationFix::missing, maxRange = LocationFix::missing;
    double speedMps = LocationFix::missing;
    int8_t charging = -1, warning = -1;
    char gear = 0;
    uint8_t reserved[5]{};
};
constexpr unsigned isKey = 1, hasFix = 2;
constexpr unsigned requestFix = 1, ownMedia = 2, navigationAudio = 4;
constexpr unsigned motionBit = 1u << 7, ringingBit = 1u << 8, activeBit = 1u << 9;
constexpr unsigned callBits = ringingBit | activeBit;
constexpr unsigned controlBits = requestFix | ownMedia | navigationAudio | motionBit | callBits;
static_assert((statusFields & controlBits) == 0, "overlapping vehicle requests");

static_assert(sizeof(Header) == 24 && sizeof(Update) == 160, "unexpected input packet ABI");
bool fresh(const Header &h) {
    const auto t = now();
    return h.protocol == version && h.timestamp <= t && h.timestamp >= t - timeoutMs;
}
} // namespace

VehicleLink::~VehicleLink() = default;

void VehicleLink::reset() {
    epoch = generation = 0;
    location = captured = confirmed = prompt = false;
    motion = false;
    phone = PhoneState::None;
    fields = 0;
    nextAttempt = lastSeen = 0;
}

bool VehicleLink::attach(bool gui) {
    if (!bus) bus = std::make_unique<VehicleBus>(gui);
    const auto current = bus->epoch();
    if (epoch != current) {
        bool wasConnected = epoch != 0;
        reset();
        // Surface a disconnect for at least one tick between endpoint changes.
        if (wasConnected) return false;
        epoch = current;
        if (epoch) lastSeen = now();
    }
    return epoch != 0;
}

bool VehicleLink::pollHost() {
    if (!attach(true)) return false;
    const auto t = now();
    bool sample = false;
    for (int i = 0; i < 16; ++i) {
        Header h;
        int result = bus->read(epoch,&h,sizeof h);
        if (!result) break;
        if (result < 0 || !fresh(h) || (h.flags & ~(controlBits | statusFields)) ||
            (h.flags & callBits) == callBits ||
            ((h.flags & navigationAudio) && (!h.generation || !(h.flags & ownMedia)))) {
            reset();
            return false;
        }
        lastSeen = h.timestamp;
        generation = h.generation;
        location = h.flags & requestFix;
        captured = h.flags & ownMedia;
        prompt = h.flags & navigationAudio;
        fields = h.flags & statusFields;
        motion = h.flags & motionBit;
        phone = (h.flags & ringingBit) ? PhoneState::Ringing :
                (h.flags & activeBit) ? PhoneState::Active : PhoneState::None;
        sample = true;
    }
    if (t - lastSeen >= timeoutMs) { reset(); return false; }
    return sample;
}

bool VehicleLink::transmit(const VehicleMessage &message) {
    if (!linked() || now() - lastSeen >= timeoutMs) return false;
    Update u{};
    u.header.generation = generation;
    if (message.kind == VehicleMessage::Key) {
        if (!generation) return false;
        u.header.flags = isKey;
        u.action = uint8_t(message.action);
        u.down = message.down;
    } else {
        u.rhd = message.state.rightHandDrive;
        u.night = message.state.night;
        const auto &status = message.state.status;
        const auto mask = requestedStatus() & status.requested;
        if (mask & rangeFields) u.rangeKm = status.rangeKm;
        if (mask & outsideField) u.outsideC = status.outsideC;
        if (mask & insideField) u.insideC = status.insideC;
        if (mask & warningFields) u.warning = status.rangeWarning;
        if (mask & (1u << 22)) u.energy = status.energyWh;
        if (mask & (1u << 23)) u.capacity = status.capacityWh;
        if (mask & (1u << 24)) u.soc = status.socPercent;
        if (mask & (1u << 25)) u.charging = status.charging;
        if (mask & maxRangeField) u.maxRange = status.maxRangeKm;
        u.header.flags = mask;
        if (wantsMotion()) {
            u.header.flags |= motionBit;
            u.speedMps = message.state.motion.speedMps;
            u.gear = message.state.motion.gear;
        }
        const auto &f = message.state.fix;
        if (wantsLocation() && f.valid) {
            u.header.flags |= hasFix;
            u.utcMs = f.utcMs;
            u.latitude = f.latitude;
            u.longitude = f.longitude;
            u.altitude = f.altitudeM;
            u.speed = f.speedMps;
            u.course = f.courseDeg;
            u.hdop = f.hdop;
            u.satellites = f.satellites;
        }
    }
    if (bus->send(epoch,&u,sizeof u)) return true;
    reset();
    return false;
}

bool VehicleLink::publish(const VehicleState &state) {
    VehicleMessage message;
    message.state = state;
    return transmit(message);
}
bool VehicleLink::key(WheelAction action, bool down) {
    return transmit({VehicleMessage::Key, action, down, {}});
}

void VehicleLink::request(uint64_t current, bool gps, bool projecting, uint32_t status,
                          bool playing, bool speed, PhoneState call) {
    const auto t = now();
    gps = gps && current;
    status = current ? status & statusFields : 0;
    if (!attach(false)) return;
    if (t - lastSeen >= timeoutMs) { reset(); return; }
    // No steering takeover or sensitive samples until the initial neutral
    // snapshot actually came back. D-Bus ownership alone proves no delivery.
    if (!confirmed) {
        current = 0;
        gps = false;
        status = 0;
    }
    const bool capture = current || (captured && projecting);
    speed = speed && current;
    if (!current) call = PhoneState::None;
    playing = playing && current && projecting;
    if (generation == current && gps == location && captured == capture &&
               status == fields && playing == prompt && motion == speed && phone == call &&
               t < nextAttempt) return;
    Header h;
    h.generation = generation = current;
    location = gps;
    captured = capture;
    prompt = playing;
    fields = status;
    motion = speed;
    phone = call;
    h.flags = (gps ? requestFix : 0) | (capture ? ownMedia : 0) |
              (playing ? navigationAudio : 0) | (speed ? motionBit : 0) | fields |
              (phone == PhoneState::Ringing ? ringingBit : phone == PhoneState::Active ? activeBit : 0);
    nextAttempt = t + 150;
    if (!bus->send(epoch,&h,sizeof h)) reset();
}

bool VehicleLink::receive(VehicleMessage &message) {
    for (int i = 0; linked() && i < 16; ++i) {
        Update u;
        int result = bus->read(epoch,&u,sizeof u);
        if (!result) return false;
        const Header &h = u.header;
        if (result < 0 || !fresh(h) || (h.flags != isKey && (h.flags & ~(hasFix | motionBit | statusFields)))) {
            reset();
            return false;
        }
        if (h.generation != generation) continue;
        lastSeen = h.timestamp;
        if (h.flags == isKey) {
            if (!generation || u.action > uint8_t(WheelAction::PhoneEnd) || u.down > 1) continue;
            message = {VehicleMessage::Key, WheelAction(u.action), u.down != 0, {}};
        } else {
            if (!confirmed) {
                confirmed = true;
                std::fprintf(stderr,"AllPlay inputs receiver: two-way link ready\n");
            }
            message = {};
            message.state.rightHandDrive = u.rhd;
            message.state.night = u.night;
            if (fields && fields == (h.flags & statusFields))
                message.state.status = {u.rangeKm, u.outsideC, u.insideC, fields, u.soc,
                                        u.energy, u.capacity, u.maxRange, u.charging, u.warning};
            if (wantsMotion() && (h.flags & motionBit))
                message.state.motion = {u.speedMps, uint64_t(h.timestamp), u.gear};
            if (wantsLocation() && (h.flags & hasFix))
                message.state.fix = {u.utcMs, u.latitude, u.longitude, u.altitude,
                                     u.speed, u.course, u.hdop, u.satellites, true};
        }
        return true;
    }
    return false;
}
} // namespace allplay
